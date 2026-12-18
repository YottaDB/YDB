/****************************************************************
 *								*
 * Copyright (c) 2019-2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include <math.h>

#include "gtm_ctype.h"
#include "libyottadb_int.h"
#include "ydb_encode_decode.h"
#include "op_zyencode_zydecode.h"		/* for yed_encode_json() */
#include "namelook.h"
#include "deferred_events_queue.h"
#include "zshow.h"				/* for format2zwr() */

GBLREF	volatile int4		outofband;

STATICDEF	ydb_var_types	encode_type;
STATICDEF	char		*errmsg = NULL;
STATICDEF	unsigned int	value_size = 0;	/* Size of yed_value_pool */

#define	YED_SUBS_SIZE	64	/* Size of the buffer that each subscript has until it needs a longer one */
#define	YED_SUBS_KEEP	(2 * MAX_KEY_SZ)	/* Most room in a subscript's own buffer that an encode keeps for the next */
#define	YED_VALUE_SIZE	1024	/* Size of the buffer that values are read in to until one needs a longer one */

/* The subscripts of one yed_encode_object() or yed_encode_array() call, YDB_MAX_SUBS for its current node followed by
 * YDB_MAX_SUBS for its next node, and the YED_SUBS_SIZE-byte buffer that each of them starts with
 */
typedef struct
{
	ydb_buffer_t	subs[2 * YDB_MAX_SUBS];
	char		buffs[2 * YDB_MAX_SUBS][YED_SUBS_SIZE];
} yed_subs_t;

/* yed_encode_object() and yed_encode_array() each run once for every JSON object or array, so they allocate neither
 * their subscripts nor the buffer they read values in to. Both stay from one encode to the next, so that a later encode
 * allocates nothing for them, and reads each subscript and value once, unless it needs more room than any read before
 * it, or is a local variable's subscript longer than YED_SUBS_KEEP bytes.
 *
 * yed_subs_levels[n] holds the subscripts of the call whose subs_used is n. A call still uses its subscripts while the
 * calls it makes run, and each of those has one more subscript, so no two calls in progress use the same entry. A
 * subscript's buffer has room for YED_SUBS_SIZE - 1 bytes and a NUL, and yed_subs_room() gives a longer subscript a
 * buffer of its own. yed_subs_room() gives a subscript of at most YED_SUBS_KEEP bytes, as any subscript of a global
 * variable is, room for at most YED_SUBS_KEEP bytes. yed_trim_subs() frees any buffer with more room when an encode is
 * done, so the memory kept for subscripts depends on the subscripts that the encodes read, and not on how long a
 * subscript of a local variable can be.
 *
 * yed_value_pool is the buffer that every call reads values in to, as each value is copied in to a Jansson value before
 * another one is read. It starts with YED_VALUE_SIZE bytes, and yed_get() replaces it with a longer one when a value
 * needs more room, so it is at most as long as the longest string and a NUL. Unlike the subscript buffers, it is not
 * cut back when an encode is done, so that later encodes of long values read them without growing it again. The memory
 * that it keeps is at most that of one string, while without yed_trim_subs(), the subscript buffers of all the levels
 * could keep many times that.
 */
STATICDEF	yed_subs_t	*yed_subs_levels[YDB_MAX_SUBS + 1];
STATICDEF	int		yed_subs_over;	/* Subscript buffers with room for more than YED_SUBS_KEEP bytes */
STATICDEF	char		*yed_value_pool = NULL;

STATICDEF	boolean_t	yed_full_precision;	/* Write reals with YED_MAX_PRECISION; see yed_encode_json() */
/* The Jansson tree that yed_encode_json() builds. It is a static and not a local so that the error_encountered block in
 * yed_encode_json() can free the tree after an error. yed_encode_json() sets the tree after the setjmp() in
 * ESTABLISH_NORET, and C leaves a local that changed after a setjmp() indeterminate after the longjmp() of an error.
 */
STATICDEF	json_t		*yed_encode_tree;

#define	YED_DUMP_SIZE	4096	/* Size of the buffer that yed_dump_append() starts the JSON in */

typedef struct
{
	char	*buf;		/* The JSON written so far, in a buffer from system_malloc() */
	size_t	used;		/* Bytes of JSON in buf */
	size_t	size;		/* Bytes allocated for buf */
	size_t	failed_size;	/* Bytes that realloc() could not allocate, or 0 */
	int	failed_errno;	/* errno from that realloc() */
} yed_dump_t;

STATICFNDCL	ydb_buffer_t		*yed_subs(int subs_used);
STATICFNDCL	void			yed_subs_room(ydb_buffer_t *sub, unsigned int len);
STATICFNDCL	void			yed_trim_subs(void);
STATICFNDCL	inline void		yed_copy_subs(ydb_buffer_t *dst, const ydb_buffer_t *src, int count);
STATICFNDCL	inline int		yed_data(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
						unsigned int *ret_value);
STATICFNDCL	inline int		yed_get(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
						ydb_buffer_t *value);
STATICFNDCL	void			yed_value_room(unsigned int len) __attribute__ ((noinline));
STATICFNDCL	inline void		yed_free_tree(void);
STATICFNDCL	void			yed_gvundef(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray)
						__attribute__ ((noinline));
STATICFNDCL	inline int		yed_node_next(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
						int *ret_subs_used, ydb_buffer_t *ret_subsarray);
STATICFNDCL	inline int		yed_subscript_next(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray);
STATICFNDCL	inline int		yed_subscript_previous(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray);
STATICFNDCL	int			yed_encode_object(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
						unsigned int data_value, json_t *obj, int *ret_subs_used,
						ydb_buffer_t *ret_subsarray);
STATICFNDCL	int			yed_encode_array(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
						json_t *obj, int *ret_subs_used, ydb_buffer_t *ret_subsarray);
STATICFNDCL	inline int		yed_significant_digits(ydb_buffer_t buff);
STATICFNDCL	json_type		yed_value_type(ydb_buffer_t *buff, long long *value_ll, double *value_d);
STATICFNDCL	boolean_t		yed_array_test(const ydb_buffer_t *varname, int order_subs_used,
						ydb_buffer_t *order_subsarray, int *status);
STATICFNDCL	boolean_t		yed_integer_value(ydb_buffer_t buff, long long *value);
STATICFNDCL	inline boolean_t	yed_is_prefixed_integer(ydb_buffer_t buff, long long *value);
STATICFNDCL	inline boolean_t	yed_is_prefixed_real(ydb_buffer_t buff, double *value);
STATICFNDCL	inline boolean_t	yed_is_object(ydb_buffer_t buff);
STATICFNDCL	inline boolean_t	yed_is_array(ydb_buffer_t buff);
STATICFNDCL	inline boolean_t	yed_is_true(ydb_buffer_t buff);
STATICFNDCL	inline boolean_t	yed_is_false(ydb_buffer_t buff);
STATICFNDCL	inline boolean_t	yed_is_null(ydb_buffer_t buff);
STATICFNDCL	inline boolean_t	yed_is_descendant_of(int subs_used, const ydb_buffer_t *subsarray, int next_subs_used,
						ydb_buffer_t *next_subsarray);
STATICFNDCL	inline boolean_t	yed_same_node_next(int cur_subs_used, const ydb_buffer_t *cur_subsarray, int next_subs_used,
						ydb_buffer_t *next_subsarray);
STATICFNDCL	inline size_t		yed_shorten_reals(char *json);
STATICFNDCL	inline char		*yed_node_name(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray);
STATICFNDCL	int			yed_dump_append(const char *piece, size_t len, void *data);

/*
 * Routine to encode a local or global in to a formatted string
 *
 * Parameters:
 *   varname    - Gives name of local or global variable
 *   subs_used	- Count of subscripts already setup for source array (subtree root)
 *   subsarray  - an array of subscripts used to process source array, already containing "subs_used" subscripts
 *   format	- Format of string to be encoded (currently always "JSON" and ignored - for future use)
 *   ret_value	- Value fetched from local/global variable encoded in to a formatted string stored/returned here
 *
 *  NOTE: Caller of ydb_encode_s() must supply a pointer to an empty ydb_string_t struct for the ret_value argument
 *	  ret_value->address must be NULL and ret_value->length must be set to 0
 *	  When ydb_encode_s() returns, without an error, ret_value will contain a pointer to a callee-allocated
 *	  buffer containing the JSON-formatted string in ret_value->address, and ret_value->length will be
 *	  set to the length of the string (not including the trailing NUL byte)
 *	  Caller will be required to free the memory at ret_value->address, as it will be allocated on the heap
 */
int	ydb_encode_s(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
			const char *format, ydb_string_t *ret_value)
{
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	VERIFY_NON_THREADED_API;	/* Clears a global variable "caller_func_is_stapi" set by SimpleThreadAPI caller
					 * so needs to be first invocation after SETUP_THREADGBL_ACCESS to avoid any error
					 * scenarios from not resetting this global variable even though this function returns.
					 */
	return yed_encode_json(varname, subs_used, subsarray, format, ret_value, FALSE);
}

/*
 * Encodes the local or global variable named by varname, subs_used, and subsarray as a JSON string in ret_value. format
 * is currently ignored, but may be used in the future to select a variant of JSON. ydb_encode_s() calls this function
 * with m_command FALSE, and op_zyencode() calls it with m_command TRUE. YED_INIT and YED_DONE start and end it as each
 * caller needs, and each return after YED_INIT runs YED_DONE first, as any return added later must.
 */
int yed_encode_json(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray, const char *format,
			ydb_string_t *ret_value, boolean_t m_command)
{
	ydb_buffer_t	*next_subsarray;
	boolean_t	error_encountered;
	unsigned int	data_value;
	int		encode_svn_index, status = YDB_OK, next_subs_used, i;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	YED_INIT(LYDB_RTN_ENCODE, m_command);	/* Note: macro could return in case of errors */
	assert(!yed_encode_running);	/* yed_encode_json() sets it to TRUE, and should never be nested */
	assert(NULL == yed_encode_tree);	/* Each return below frees it */
	ESTABLISH_NORET(ydb_simpleapi_ch, error_encountered);
	if (error_encountered)
	{
		system_free(errmsg);
		errmsg = NULL;
		yed_trim_subs();
		yed_free_tree();
		yed_encode_running = FALSE;
		REVERT;
		YED_DONE(m_command);
		return ((ERR_TPRETRY == SIGNAL) ? YDB_TP_RESTART : -(TREF(ydb_error_code)));
	}
	/* Check if an outofband action that might care about has popped up */
	if (outofband)
		outofband_action(FALSE);
	yed_encode_running = TRUE;
	yed_full_precision = FALSE;
	/* Do some validation */
	VALIDATE_VARNAME(varname, subs_used, FALSE, LYDB_RTN_ENCODE, -1, encode_type, encode_svn_index);
	if (NULL == ret_value)
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
			LEN_AND_LIT("NULL ret_value"), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_ENCODE)));
	for (i = 0; i < subs_used; i++)
	{
		if (subsarray[i].len_alloc < subsarray[i].len_used)
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
				LEN_AND_LIT("len_alloc < len_used for at least 1 subscript in subsarray"),
				LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_ENCODE)));
		if ((0 != subsarray[i].len_used) && (NULL == subsarray[i].buf_addr))
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
				LEN_AND_LIT("len_used is non-zero and buf_addr is NULL for at least 1 subscript in subsarray"),
				LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_ENCODE)));
	}
	if (YDB_OK != (status = yed_data(varname, subs_used, subsarray, &data_value)))	/* Note assignment */
	{
		yed_encode_running = FALSE;
		REVERT;
		assert(ENCODE_DECODE_IS_CALLER);	/* The last SimpleAPI call made ydb_encode_s() active again */
		YED_DONE(m_command);
		return status;
	}
	if (YDB_DATA_UNDEF == data_value)	/* no subtree */
	{	/* The error names the node, as LVUNDEF and GVUNDEF do in M; the error_encountered block above frees errmsg */
		errmsg = yed_node_name(varname, subs_used, subsarray);
		switch (encode_type)
		{
			case LYDB_VARREF_LOCAL:
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_LVUNDEF, 2, LEN_AND_STR(errmsg));
				break;
			case LYDB_VARREF_GLOBAL:
			default:
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_GVUNDEF, 2, LEN_AND_STR(errmsg));
				break;
		}
	}
	if (!yed_dl_complete)
		yed_dl_load((char *)LYDBRTNNAME(LYDB_RTN_ENCODE));
	if (NULL == yed_value_pool)	/* The first encode of the process */
	{
		yed_value_pool = system_malloc(YED_VALUE_SIZE);
		value_size = YED_VALUE_SIZE;
	}
	/* Read the next node in to the next node's subscripts of the yed_encode_array() or yed_encode_object() call
	 * below, as that call reads it in to them again before it uses them
	 */
	next_subsarray = yed_subs(subs_used) + YDB_MAX_SUBS;
	if ((YDB_DATA_NOVALUE_DESC == data_value) &&	/* Note assignment */
		(YDB_OK == (status = yed_node_next(varname, subs_used, subsarray, &next_subs_used, next_subsarray))) &&
		yed_array_test(varname, subs_used + 1, next_subsarray, &status))
	{
		yed_encode_tree = yed_new_array();
		status = yed_encode_array(varname, subs_used, subsarray, yed_encode_tree, NULL, NULL);
	}
	else if (YDB_OK == status)
	{
		yed_encode_tree = yed_new_object();
		status = yed_encode_object(varname, subs_used, subsarray, data_value, yed_encode_tree, NULL, NULL);
		if (JSON_ARRAY == status)
		{	/* The node's value is $char(0)_"[]", so it is an array, not an object: an empty one if it has no
			 * nodes under it
			 */
			yed_free_tree();
			yed_encode_tree = yed_new_array();
			if (YDB_DATA_VALUE_NODESC == data_value)
				status = YDB_OK;
			else
				status = yed_encode_array(varname, subs_used, subsarray, yed_encode_tree, NULL, NULL);
		}
	}
	yed_trim_subs();
	if (YDB_ERR_NODEEND == status)	/* YDB_ERR_NODEEND is not a real error */
		status = YDB_OK;
	if (YDB_OK != status)
	{
		switch (status)
		{
			case ERR_JANSSONENCODEERROR:
				assert(NULL != errmsg);
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_JANSSONENCODEERROR, 4,
					LEN_AND_STR(errmsg), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_ENCODE)));
				break;
			default:
				yed_free_tree();
				yed_encode_running = FALSE;
				REVERT;
				break;
		}
		assert(ENCODE_DECODE_IS_CALLER);	/* The last SimpleAPI call made ydb_encode_s() active again */
		YED_DONE(m_command);
		return status;
	}
	/* json_dump_callback() writes the JSON in pieces, which yed_dump_append() adds to a buffer that realloc() grows
	 * in place when it can, and the buffer is then cut to the length of the JSON, so it is returned without a copy
	 * and is no longer than it needs to be. The caller frees it. Jansson writes every real in it with the same
	 * precision. While the tree was built above, yed_value_type() and yed_is_prefixed_real() set yed_full_precision
	 * if any real needs more than YED_PRECISION significant digits or is subnormal, as a subnormal double can have
	 * fewer. If yed_full_precision is FALSE, write every real with YED_PRECISION. If it is TRUE, write every real
	 * with YED_MAX_PRECISION, which is exact for any double, and have yed_shorten_reals() rewrite each one with the
	 * fewest digits it needs. From Jansson 2.14.1, a precision of 0, the default, writes each real with the fewest
	 * digits it needs, but earlier versions write 17 digits by default.
	 */
	{
		yed_dump_t	dump;
		intrpt_state_t	prev_intrpt_state;
		char		*buf, error_str[YDB_MAX_ERRORMSG];

		dump.size = YED_DUMP_SIZE;
		dump.used = dump.failed_size = 0;
		dump.buf = system_malloc(dump.size);
		/* Jansson ignores what yed_dump_append() returns for the key of an object, and goes on without the key,
		 * so failed_size, and not only what json_dump_callback() returns, shows that the JSON is not whole
		 */
		if ((0 != yed_dump_json(yed_encode_tree, yed_dump_append, &dump,
				JSON_REAL_PRECISION(yed_full_precision ? YED_MAX_PRECISION : YED_PRECISION)))
			|| (0 != dump.failed_size))
		{
			system_free(dump.buf);
			if (0 != dump.failed_size)
			{
				SNPRINTF(error_str, SIZEOF(error_str), "realloc(): %s while allocating %llu bytes",
					STRERROR(dump.failed_errno), (unsigned long long)dump.failed_size);
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(8) ERR_SYSCALL, 5, RTS_ERROR_STRING(error_str), CALLFROM,
					dump.failed_errno);
			}
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_JANSSONINVALIDJSON, 4,
				LEN_AND_LIT("Empty JSON returned"), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_ENCODE)));
		}
		dump.buf[dump.used] = '\0';
		if ((dump.used + 1) < dump.size)
		{	/* Give back what growing the buffer left unused */
			DEFER_INTERRUPTS(INTRPT_IN_FUNC_WITH_MALLOC, prev_intrpt_state);
			buf = realloc(dump.buf, dump.used + 1);
			ENABLE_INTERRUPTS(INTRPT_IN_FUNC_WITH_MALLOC, prev_intrpt_state);
			if (NULL != buf)
				dump.buf = buf;
		}
		ret_value->address = dump.buf;
		ret_value->length = dump.used;
	}
	if (yed_full_precision)
		ret_value->length = yed_shorten_reals(ret_value->address);
	assert(strlen(ret_value->address) == ret_value->length);
	yed_free_tree();
	yed_encode_running = FALSE;
	REVERT;
	assert(ENCODE_DECODE_IS_CALLER);	/* The last SimpleAPI call made ydb_encode_s() active again */
	YED_DONE(m_command);
	return status;
}

/*
 * ydb_encode_s() does some of its work with ydb_data_s(), ydb_get_s(), ydb_node_next_s(), ydb_subscript_next_s(), and
 * ydb_subscript_previous_s(), through these functions, which make it the active routine again after each call. A
 * SimpleAPI call added to this file needs a function like these, and its name in the lists of these functions in the
 * comments before ENCODE_DECODE_IS_CALLER and LIBYOTTADB_INIT2 in libyottadb_int.h.
 */
STATICFNDEF inline int yed_data(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray, unsigned int *ret_value)
{
	int	status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(LYDB_RTN_ENCODE == TREF(libyottadb_active_rtn));
	status = ydb_data_s(varname, subs_used, subsarray, ret_value);
	YED_ACTIVE_AGAIN(LYDB_RTN_ENCODE);
	return status;
}

/*
 * Reads the value of a node in to yed_value_pool with ydb_get_s(), and sets value to it. If the value is longer than
 * the buffer has room for, ydb_get_s() returns YDB_ERR_INVSTRLEN with the length it needs in value->len_used, so
 * yed_value_room() gives the buffer room for it, and this calls again. So a value takes at most two calls, unless
 * another process makes it longer between them. yed_gvundef() handles a GVUNDEF.
 */
STATICFNDEF inline int yed_get(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
			ydb_buffer_t *value)
{
	int	status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(LYDB_RTN_ENCODE == TREF(libyottadb_active_rtn));
	for ( ; ; )
	{
		value->buf_addr = yed_value_pool;
		value->len_alloc = value_size - 1;	/* Less 1 for the NUL that yed_value_type() writes after a number */
		status = ydb_get_s(varname, subs_used, subsarray, value);
		YED_ACTIVE_AGAIN(LYDB_RTN_ENCODE);
		/* An INVSTRLEN issued as an error, for another reason, leaves len_used no longer than len_alloc */
		if ((YDB_ERR_INVSTRLEN != status) || (value->len_used <= value->len_alloc))
			break;
		yed_value_room(value->len_used);
	}
	if (YDB_ERR_GVUNDEF == status)
		yed_gvundef(varname, subs_used, subsarray);
	return status;
}

/*
 * Replaces yed_value_pool with a buffer that has room for len bytes and a NUL, at least twice as long as the one it
 * replaces, or as long as the longest string and a NUL, so that later values that are a little longer seldom need
 * another. This is a function of its own, which is never inlined, so that yed_get(), which runs for every node with a
 * value, stays small enough to inline.
 */
STATICFNDEF void yed_value_room(unsigned int len)
{
	char		*buf_addr;
	unsigned int	size;

	size = MAX(len + 1, MIN(2 * value_size, (unsigned int)YDB_MAX_STR + 1));
	assert(YED_VALUE_SIZE < size);
	buf_addr = system_malloc(size);
	system_free(yed_value_pool);
	yed_value_pool = buf_addr;
	value_size = size;
}

/* Another process killed the node after yed_encode_json() found it. ydb_get_s() returns GVUNDEF without setting
 * $ZSTATUS (see op_gvget()), so set it, with the node's name, for the caller of ydb_encode_s() and for
 * ENCODE_DECODE_NESTED_RTS_ERROR in op_zyencode(), and copy it to the error string of ydb_encode_st(). This is a
 * function of its own, which is never inlined, so that yed_get(), which runs for every node with a value, stays small
 * enough to inline.
 */
STATICFNDEF __attribute__ ((noinline)) void yed_gvundef(const ydb_buffer_t *varname, int subs_used,
			const ydb_buffer_t *subsarray)
{
	char	*node;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	node = yed_node_name(varname, subs_used, subsarray);
	SETUP_GENERIC_ERROR_2PARMS(ERR_GVUNDEF, STRLEN(node), node);
	system_free(node);
	SET_ERRSTR_FROM_ZSTATUS_IF_NOT_NULL(TREF(stapi_errstr));
}

/* Frees the Jansson tree */
STATICFNDEF inline void yed_free_tree(void)
{
	yed_object_decref(yed_encode_tree);
	yed_encode_tree = NULL;
}

/*
 * Returns the subscripts of the yed_encode_object() or yed_encode_array() call whose subs_used is the same as the
 * argument: YDB_MAX_SUBS for its current node, followed by YDB_MAX_SUBS for its next node. Allocates them, each with a
 * buffer of YED_SUBS_SIZE bytes, the first time a call with that many subscripts needs them, and keeps them.
 */
STATICFNDEF ydb_buffer_t *yed_subs(int subs_used)
{
	yed_subs_t	*level;
	int		i;

	assert((0 <= subs_used) && (YDB_MAX_SUBS >= subs_used));
	level = yed_subs_levels[subs_used];
	if (NULL == level)
	{
		level = system_malloc(SIZEOF(yed_subs_t));
		for (i = 0; (2 * YDB_MAX_SUBS) > i; i++)
		{
			level->subs[i].len_alloc = YED_SUBS_SIZE - 1;	/* Less 1 for the NUL written after a subscript */
			level->subs[i].len_used = 0;
			level->subs[i].buf_addr = level->buffs[i];
		}
		yed_subs_levels[subs_used] = level;
	}
	return level->subs;
}

/*
 * Gives a subscript a buffer of its own with room for len bytes and a NUL, or more, and keeps what the subscript holds.
 * The room is at least doubled, so that subscripts that get longer from node to node seldom need more, but is only
 * YED_SUBS_KEEP bytes when doubling would pass that and len does not, so that the buffer stays for the next encode. So
 * the room is always at least YED_SUBS_SIZE bytes, which shows that a subscript has a buffer of its own.
 */
STATICFNDEF void yed_subs_room(ydb_buffer_t *sub, unsigned int len)
{
	char		*buf_addr;
	unsigned int	len_alloc;

	assert((len > sub->len_alloc) && (sub->len_used <= sub->len_alloc));
	len_alloc = MAX(len, 2 * sub->len_alloc);
	if ((YED_SUBS_KEEP < len_alloc) && (YED_SUBS_KEEP >= len))
		len_alloc = YED_SUBS_KEEP;
	assert(YED_SUBS_SIZE <= len_alloc);
	buf_addr = system_malloc((size_t)len_alloc + 1);	/* Add 1 for the NUL written after a subscript */
	memcpy(buf_addr, sub->buf_addr, sub->len_used);
	if (YED_SUBS_SIZE <= sub->len_alloc)	/* The buffer it had was its own too */
	{
		system_free(sub->buf_addr);
		if (YED_SUBS_KEEP < sub->len_alloc)
			yed_subs_over--;
	}
	sub->buf_addr = buf_addr;
	sub->len_alloc = len_alloc;
	if (YED_SUBS_KEEP < len_alloc)
		yed_subs_over++;
}

/* Frees each subscript buffer with room for more than YED_SUBS_KEEP bytes, and gives its subscript back the buffer it
 * starts with, so that an encode keeps no more memory for the subscripts of a local variable than a global one can need
 */
STATICFNDEF void yed_trim_subs(void)
{
	yed_subs_t	*level;
	ydb_buffer_t	*sub;
	int		i, j;

	for (i = 0; (0 < yed_subs_over) && (YDB_MAX_SUBS >= i); i++)
	{
		level = yed_subs_levels[i];
		if (NULL == level)
			continue;
		for (j = 0; (2 * YDB_MAX_SUBS) > j; j++)
		{
			sub = &level->subs[j];
			if (YED_SUBS_KEEP < sub->len_alloc)
			{
				system_free(sub->buf_addr);
				sub->buf_addr = level->buffs[j];
				sub->len_alloc = YED_SUBS_SIZE - 1;	/* Less 1 for the NUL written after a subscript */
				sub->len_used = 0;
				yed_subs_over--;
			}
		}
	}
	assert(0 == yed_subs_over);
}

/* Copies the first count subscripts of src to dst */
STATICFNDEF inline void yed_copy_subs(ydb_buffer_t *dst, const ydb_buffer_t *src, int count)
{
	for (int i = 0; i < count; i++)
	{
		if (dst[i].len_alloc < src[i].len_used)
		{
			dst[i].len_used = 0;	/* What it holds is replaced below, so yed_subs_room() need not keep it */
			yed_subs_room(&dst[i], src[i].len_used);
		}
		dst[i].len_used = src[i].len_used;
		memcpy(dst[i].buf_addr, src[i].buf_addr, src[i].len_used);
	}
}

/*
 * Calls ydb_node_next_s(), which sets ret_subsarray to the subscripts of the node after the one at subsarray and
 * *ret_subs_used to their count. If one of them doesn't fit in its buffer, ydb_node_next_s() returns YDB_ERR_INVSTRLEN
 * without issuing the error, as yed_encode_json() is running, with *ret_subs_used as the index of that subscript and
 * its len_used as the room it needs, so this gives it that room and calls again.
 */
STATICFNDEF inline int yed_node_next(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray, int *ret_subs_used,
			ydb_buffer_t *ret_subsarray)
{
	ydb_buffer_t	*sub;
	unsigned int	len;
	int		status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(LYDB_RTN_ENCODE == TREF(libyottadb_active_rtn));
	for ( ; ; )
	{
		*ret_subs_used = YDB_MAX_SUBS;
		status = ydb_node_next_s(varname, subs_used, subsarray, ret_subs_used, ret_subsarray);
		YED_ACTIVE_AGAIN(LYDB_RTN_ENCODE);
		/* An INVSTRLEN that was issued as an error, for another reason, leaves *ret_subs_used as it was */
		if ((YDB_ERR_INVSTRLEN != status) || (YDB_MAX_SUBS == *ret_subs_used))
			return status;
		sub = &ret_subsarray[*ret_subs_used];
		len = sub->len_used;
		sub->len_used = 0;	/* The next call replaces what it holds, so yed_subs_room() need not keep it */
		yed_subs_room(sub, len);
	}
}

/*
 * Calls ydb_subscript_next_s() to replace the last of the subs_used subscripts in subsarray with the one after it at
 * its level. If that one doesn't fit in the buffer, ydb_subscript_next_s() returns YDB_ERR_INVSTRLEN without issuing
 * the error, as yed_encode_json() is running, with len_used as the room it needs, so this sets len_used back to the
 * length of the subscript that the buffer still holds, gives it that room, and calls again.
 */
STATICFNDEF inline int yed_subscript_next(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray)
{
	ydb_buffer_t	*sub;
	unsigned int	len_used, len;
	int		status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(LYDB_RTN_ENCODE == TREF(libyottadb_active_rtn));
	sub = &subsarray[subs_used - 1];
	for ( ; ; )
	{
		len_used = sub->len_used;
		status = ydb_subscript_next_s(varname, subs_used, subsarray, sub);
		YED_ACTIVE_AGAIN(LYDB_RTN_ENCODE);
		/* An INVSTRLEN that was issued as an error, for another reason, leaves len_used as it was */
		if ((YDB_ERR_INVSTRLEN != status) || (sub->len_used <= sub->len_alloc))
			return status;
		len = sub->len_used;
		sub->len_used = len_used;
		yed_subs_room(sub, len);
	}
}

/*
 * Calls ydb_subscript_previous_s() to replace the last of the subs_used subscripts in subsarray with the one before it
 * at its level, and gives that one more room when it needs it, as yed_subscript_next() does.
 */
STATICFNDEF inline int yed_subscript_previous(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray)
{
	ydb_buffer_t	*sub;
	unsigned int	len_used, len;
	int		status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(LYDB_RTN_ENCODE == TREF(libyottadb_active_rtn));
	sub = &subsarray[subs_used - 1];
	for ( ; ; )
	{
		len_used = sub->len_used;
		status = ydb_subscript_previous_s(varname, subs_used, subsarray, sub);
		YED_ACTIVE_AGAIN(LYDB_RTN_ENCODE);
		/* An INVSTRLEN that was issued as an error, for another reason, leaves len_used as it was */
		if ((YDB_ERR_INVSTRLEN != status) || (sub->len_used <= sub->len_alloc))
			return status;
		len = sub->len_used;
		sub->len_used = len_used;
		yed_subs_room(sub, len);
	}
}

STATICFNDEF int yed_encode_object(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
			unsigned int data_value, json_t *obj, int *ret_subs_used, ydb_buffer_t *ret_subsarray)
{
	ydb_buffer_t	*cur_subsarray, *next_subsarray, cur_value = {0};
	const char	*root;
	long long	value_ll;
	double		value_d;
	int		return_code, cur_subs_used, next_subs_used, status = YDB_OK;
	json_type	type;
	json_t		*cur, *val;
	boolean_t	has_value;

	cur = obj;
	root = "";	/* Used as a special JSON key to hold values at M array nodes that also have children at higher levels.
			 * An empty string is allowed as a key in JSON, but not as a subscript in M (by default).
			 */
	cur_subsarray = yed_subs(subs_used);
	next_subsarray = &cur_subsarray[YDB_MAX_SUBS];
	yed_copy_subs(cur_subsarray, subsarray, subs_used);
	cur_subs_used = subs_used;
	has_value = (0 != (data_value % 2));
	if (has_value)	/* Handle root of tree's value if it has one */
	{
		if (YDB_OK != (status = yed_get(varname, subs_used, subsarray, &cur_value)))	/* Note assignment */
			return status;
		/* $char(0)_"{}" and $char(0)_"[]" aren't values of the node, so neither is written as its "" key; see
		 * yed_decode_constant(). $char(0)_"{}" says the node is an object, which obj is.
		 */
		if (yed_is_object(cur_value))
			has_value = FALSE;
		else if (yed_is_array(cur_value))
		{	/* $char(0)_"[]" says the node is an array, unless the subscripts under it aren't exactly 0 through
			 * n - 1, so return JSON_ARRAY for the caller to write one in place of obj. Only the top node of
			 * ydb_encode_s() can have a value and nothing under it here, and that is an empty array.
			 */
			has_value = FALSE;
			if (YDB_DATA_VALUE_NODESC == data_value)
			{
				assert(NULL == ret_subs_used);
				status = JSON_ARRAY;
			}
			else
			{
				status = yed_node_next(varname, subs_used, subsarray, &next_subs_used, next_subsarray);
				if ((YDB_OK == status) && yed_array_test(varname, subs_used + 1, next_subsarray, &status))
					status = JSON_ARRAY;
			}
		}
		else if (0 == cur_value.len_used)
			val = yed_new_string(cur_value.buf_addr, cur_value.len_used);
		else if (yed_is_true(cur_value))
			val = yed_new_true();
		else if (yed_is_false(cur_value))
			val = yed_new_false();
		else if (yed_is_null(cur_value))
			val = yed_new_null();
		else if (JSON_INTEGER == (type = yed_value_type(&cur_value, &value_ll, &value_d)))	/* Note assignment */
			val = yed_new_integer(value_ll);
		else if (JSON_REAL == type)
			val = yed_new_real(value_d);
		else
			val = yed_new_string(cur_value.buf_addr, cur_value.len_used);
		/* A NULL val, as from a string that isn't valid UTF-8, makes yed_set_object() return -1 */
		if (has_value && (-1 == yed_set_object(cur, root, val)))
		{
			char	*errsrc;
			int	len, errmsg_len;
			mval	src, dst;

			len = cur_value.len_used;
			errsrc = system_malloc(len);
			memcpy(errsrc, cur_value.buf_addr, len);
			src.mvtype = MV_STR;
			src.str.len = len;
			src.str.addr = errsrc;
			op_fnzwrite(FALSE, &src, &dst); /* Convert to ZWRITE format to show control characters */
			errmsg_len = varname->len_used + dst.str.len + 22;	/* 22 for string literals & NUL */
			errmsg = system_malloc(errmsg_len);
			SNPRINTF(errmsg, errmsg_len, "variable = %.*s : data = %.*s",
				varname->len_used, varname->buf_addr, dst.str.len, dst.str.addr);
			system_free(errsrc);
			return ERR_JANSSONENCODEERROR;
		}
	}
	assert((0 <= cur_subs_used) && (YDB_MAX_SUBS >= cur_subs_used));
	if (YDB_OK == status)
		status = yed_node_next(varname, cur_subs_used, cur_subsarray, &next_subs_used, next_subsarray);
	while ((YDB_OK == status) && (0 != next_subs_used))
	{
		if (!yed_is_descendant_of(subs_used, subsarray, next_subs_used, next_subsarray) ||
			yed_same_node_next(cur_subs_used, cur_subsarray, next_subs_used, next_subsarray))
		{	/* The next node is not part of this subtree or it's a local variable with its
			 * last node ending in a null subscript, so return.
			 */
			if (NULL != ret_subs_used)
			{	/* If this isn't the top level call to this function,
				 * update the return subsarray for the calling function
				 */
				*ret_subs_used = cur_subs_used;
				yed_copy_subs(ret_subsarray, cur_subsarray, cur_subs_used);
			}
			break;
		}
		assert(next_subs_used > subs_used);
		if (has_value && (0 == next_subsarray[subs_used].len_used))
		{	/* The node's value is written as its "" key, and so are the nodes under its "" subscript, but a JSON
			 * object has only one value for each key, so issue an error rather than lose one of them
			 */
			char	*node;
			int	errmsg_len;

			node = yed_node_name(varname, subs_used, subsarray);
			errmsg_len = STRLEN(node) + 86;	/* 86 for string literals & NUL */
			errmsg = system_malloc(errmsg_len);
			SNPRINTF(errmsg, errmsg_len, "node = %s : its value and the \"\" subscript under it would both be encoded"
				" as the key \"\"", node);
			system_free(node);
			status = ERR_JANSSONENCODEERROR;
			break;
		}
		/* Note assignment */
		if (YDB_OK != (status = yed_data(varname, next_subs_used, next_subsarray, &data_value)))
			break;
		if ((subs_used + 1) != next_subs_used)
		{	/* The next node is not a direct child of this one, nodes in between should be objects or arrays */
			/* Note assignment */
			if (YDB_OK != (status = yed_data(varname, subs_used + 1, next_subsarray, &data_value)))
				break;
			if ((YDB_DATA_NOVALUE_DESC == data_value) &&
					yed_array_test(varname, subs_used + 2, next_subsarray, &status))
				val = yed_new_array();
			else if (YDB_OK == status)
				val = yed_new_object();
			else
				break;
			next_subsarray[subs_used].buf_addr[next_subsarray[subs_used].len_used] = YED_NUL;
			if (-1 == yed_set_object(cur, next_subsarray[subs_used].buf_addr, val))
			{
				char	*errsrc;
				int	len, errmsg_len;
				mval	src, dst;

				len = next_subsarray[subs_used].len_used;
				errsrc = system_malloc(len);
				memcpy(errsrc, next_subsarray[subs_used].buf_addr, len);
				src.mvtype = MV_STR;
				src.str.len = len;
				src.str.addr = errsrc;
				op_fnzwrite(FALSE, &src, &dst); /* Convert to ZWRITE format to show control characters */
				errmsg_len = varname->len_used + dst.str.len + 27;	/* 27 for string literals & NUL */
				errmsg = system_malloc(errmsg_len);
				SNPRINTF(errmsg, errmsg_len, "variable = %.*s : subscript = %.*s",
					varname->len_used, varname->buf_addr, dst.str.len, dst.str.addr);
				system_free(errsrc);
				status = ERR_JANSSONENCODEERROR;
				break;
			}
			if (JSON_ARRAY == val->type)
			{
				if (YDB_OK != (status = yed_encode_array(varname, subs_used + 1, next_subsarray,
						val, &cur_subs_used, cur_subsarray)))	/* Note assignment */
					break;
			}
			else
			{
				if (YDB_OK != (status = yed_encode_object(varname, subs_used + 1, next_subsarray,
						data_value, val, &cur_subs_used, cur_subsarray)))	/* Note assignment */
					break;
			}
		}
		else if (YDB_DATA_VALUE_DESC == data_value)
		{	/* Has a subtree and data. Should be represented as an object, unless its value is $char(0)_"[]" and
			 * the subscripts under it are 0 through n - 1. This can never be YDB_DATA_NOVALUE_DESC because
			 * data_value comes from a previous call to ydb_node_next_s(), so must have data.
			 */
			val = yed_new_object();
			next_subsarray[subs_used].buf_addr[next_subsarray[subs_used].len_used] = YED_NUL;
			if (-1 == yed_set_object(cur, next_subsarray[subs_used].buf_addr, val))
			{
				char	*errsrc;
				int	len, errmsg_len;
				mval	src, dst;

				len = next_subsarray[subs_used].len_used;
				errsrc = system_malloc(len);
				memcpy(errsrc, next_subsarray[subs_used].buf_addr, len);
				src.mvtype = MV_STR;
				src.str.len = len;
				src.str.addr = errsrc;
				op_fnzwrite(FALSE, &src, &dst); /* Convert to ZWRITE format to show control characters */
				errmsg_len = varname->len_used + dst.str.len + 27;	/* 27 for string literals & NUL */
				errmsg = system_malloc(errmsg_len);
				SNPRINTF(errmsg, errmsg_len, "variable = %.*s : subscript = %.*s",
					varname->len_used, varname->buf_addr, dst.str.len, dst.str.addr);
				system_free(errsrc);
				status = ERR_JANSSONENCODEERROR;
				break;
			}
			status = yed_encode_object(varname, next_subs_used, next_subsarray, data_value, val, &cur_subs_used,
					cur_subsarray);
			if (JSON_ARRAY == status)
			{	/* The node's value is $char(0)_"[]", so it is an array: set one in place of the object */
				val = yed_new_array();
				return_code = yed_set_object(cur, next_subsarray[subs_used].buf_addr, val);
				assert(-1 != return_code);
				status = yed_encode_array(varname, next_subs_used, next_subsarray, val, &cur_subs_used,
						cur_subsarray);
			}
			if (YDB_OK != status)
				break;
		}
		else
		{	/* No subtree. Represent as an int, real, string or boolean value. */
			/* Note assignment */
			if (YDB_OK != (status = yed_get(varname, next_subs_used, next_subsarray, &cur_value)))
				break;
			if (0 == cur_value.len_used)
				val = yed_new_string(cur_value.buf_addr, cur_value.len_used);
			else if (yed_is_object(cur_value))
				val = yed_new_object();		/* $char(0)_"{}", stored by yed_decode_object() */
			else if (yed_is_array(cur_value))
				val = yed_new_array();		/* $char(0)_"[]", stored by yed_decode_array() */
			else if (yed_is_true(cur_value))
				val = yed_new_true();
			else if (yed_is_false(cur_value))
				val = yed_new_false();
			else if (yed_is_null(cur_value))
				val = yed_new_null();
			/* Note assignment */
			else if (JSON_INTEGER == (type = yed_value_type(&cur_value, &value_ll, &value_d)))
				val = yed_new_integer(value_ll);
			else if (JSON_REAL == type)
				val = yed_new_real(value_d);
			else
				val = yed_new_string(cur_value.buf_addr, cur_value.len_used);
			next_subsarray[next_subs_used - 1].buf_addr[next_subsarray[next_subs_used - 1].len_used] = YED_NUL;
			if (-1 == yed_set_object(cur, next_subsarray[next_subs_used - 1].buf_addr, val))
			{
				char	*errsrc, *errtmp;
				int	len, tmplen, errmsg_len;
				mval	src, dst;

				len = next_subsarray[next_subs_used - 1].len_used;
				errsrc = system_malloc(len);
				memcpy(errsrc, next_subsarray[next_subs_used - 1].buf_addr, len);
				src.mvtype = MV_STR;
				src.str.len = len;
				src.str.addr = errsrc;
				op_fnzwrite(FALSE, &src, &dst); /* Convert to ZWRITE format to show control characters */
				errtmp = system_malloc(dst.str.len);
				memcpy(errtmp, dst.str.addr, dst.str.len);
				tmplen = dst.str.len;
				system_free(errsrc);
				len = cur_value.len_used;
				errsrc = system_malloc(len);
				memcpy(errsrc, cur_value.buf_addr, len);
				src.mvtype = MV_STR;
				src.str.len = len;
				src.str.addr = errsrc;
				op_fnzwrite(FALSE, &src, &dst); /* Convert to ZWRITE format to show control characters */
				errmsg_len = varname->len_used + tmplen + dst.str.len + 37;	/* 37 for string literals & NUL */
				errmsg = system_malloc(errmsg_len);
				SNPRINTF(errmsg, errmsg_len, "variable = %.*s : subscript = %.*s : data = %.*s",
					varname->len_used, varname->buf_addr, tmplen, errtmp, dst.str.len, dst.str.addr);
				system_free(errsrc);
				system_free(errtmp);
				status = ERR_JANSSONENCODEERROR;
				break;
			}
			cur_subs_used = next_subs_used;
			yed_copy_subs(cur_subsarray, next_subsarray, cur_subs_used);
		}
		assert((0 <= cur_subs_used) && (YDB_MAX_SUBS >= cur_subs_used));
		/* Note assignment */
		if (YDB_OK != (status = yed_node_next(varname, cur_subs_used, cur_subsarray, &next_subs_used, next_subsarray)))
			break;
	}
	if ((YDB_OK == status) && (NULL != ret_subs_used))
	{	/* If this isn't the top level call to this function, update the return subsarray for the calling function */
		*ret_subs_used = cur_subs_used;
		yed_copy_subs(ret_subsarray, cur_subsarray, cur_subs_used);
	}
	return status;
}

STATICFNDEF int yed_encode_array(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
			json_t *obj, int *ret_subs_used, ydb_buffer_t *ret_subsarray)
{
	ydb_buffer_t	*cur_subsarray, *next_subsarray, cur_value = {0};
	long long	value_ll;
	double		value_d;
	unsigned int	data_value;
	int		return_code, cur_subs_used, next_subs_used, status = YDB_OK;
	json_type	type;
	json_t		*cur, *val;

	cur = obj;
	assert((0 <= subs_used) && (YDB_MAX_SUBS >= subs_used));
	cur_subsarray = yed_subs(subs_used);
	next_subsarray = &cur_subsarray[YDB_MAX_SUBS];
	yed_copy_subs(cur_subsarray, subsarray, subs_used);
	cur_subs_used = subs_used;
	assert((0 <= cur_subs_used) && (YDB_MAX_SUBS >= cur_subs_used));
	if (YDB_OK == status)
		status = yed_node_next(varname, cur_subs_used, cur_subsarray, &next_subs_used, next_subsarray);
	while ((YDB_OK == status) && (0 != next_subs_used))
	{
		if (!yed_is_descendant_of(subs_used, subsarray, next_subs_used, next_subsarray) ||
			yed_same_node_next(cur_subs_used, cur_subsarray, next_subs_used, next_subsarray))
		{	/* The next node is not part of this subtree or it's a local variable with its
			 * last node ending in a null subscript, so return.
			 */
			if (NULL != ret_subs_used)
			{	/* If this isn't the top level call to this function,
				 * update the return subsarray for the calling function
				 */
				*ret_subs_used = cur_subs_used;
				yed_copy_subs(ret_subsarray, cur_subsarray, cur_subs_used);
			}
			break;
		}
		assert(next_subs_used > subs_used);
		/* Note assignment */
		if (YDB_OK != (status = yed_data(varname, next_subs_used, next_subsarray, &data_value)))
			break;
		if ((subs_used + 1) != next_subs_used)
		{	/* The next node is not a direct child of this one, nodes in between should be objects or arrays */
			/* Note assignment */
			if (YDB_OK != (status = yed_data(varname, subs_used + 1, next_subsarray, &data_value)))
				break;
			if ((YDB_DATA_NOVALUE_DESC == data_value) &&
					yed_array_test(varname, subs_used + 2, next_subsarray, &status))
			{
				val = yed_new_array();
				return_code = yed_set_array(cur, val);
				assert(-1 != return_code);
				if (YDB_OK != (status = yed_encode_array(varname, subs_used + 1, next_subsarray,
						val, &cur_subs_used, cur_subsarray)))	/* Note assignment */
					break;
			}
			else if (YDB_OK == status)
			{
				val = yed_new_object();
				return_code = yed_set_array(cur, val);
				assert(-1 != return_code);
				if (YDB_OK != (status = yed_encode_object(varname, subs_used + 1, next_subsarray,
						data_value, val, &cur_subs_used, cur_subsarray)))	/* Note assignment */
					break;
			}
			else
				break;
		}
		else if (YDB_DATA_VALUE_DESC == data_value)
		{	/* Has a subtree and data. Should be represented as an object, unless its value is $char(0)_"[]" and
			 * the subscripts under it are 0 through n - 1. This can never be YDB_DATA_NOVALUE_DESC because
			 * data_value comes from a previous call to ydb_node_next_s(), so must have data.
			 */
			val = yed_new_object();
			status = yed_encode_object(varname, next_subs_used, next_subsarray, data_value, val, &cur_subs_used,
					cur_subsarray);
			if (JSON_ARRAY == status)
			{	/* The node's value is $char(0)_"[]", so it is an array: write one in place of the object */
				yed_object_decref(val);
				val = yed_new_array();
				status = yed_encode_array(varname, next_subs_used, next_subsarray, val, &cur_subs_used,
						cur_subsarray);
			}
			return_code = yed_set_array(cur, val);	/* cur frees val from here on, whatever status is */
			assert(-1 != return_code);
			if (YDB_OK != status)
				break;
		}
		else
		{	/* No subtree. Represent as an int, real, string or boolean value. */
			/* Note assignment */
			if (YDB_OK != (status = yed_get(varname, next_subs_used, next_subsarray, &cur_value)))
				break;
			if (0 == cur_value.len_used)
				val = yed_new_string(cur_value.buf_addr, cur_value.len_used);
			else if (yed_is_object(cur_value))
				val = yed_new_object();		/* $char(0)_"{}", stored by yed_decode_object() */
			else if (yed_is_array(cur_value))
				val = yed_new_array();		/* $char(0)_"[]", stored by yed_decode_array() */
			else if (yed_is_true(cur_value))
				val = yed_new_true();
			else if (yed_is_false(cur_value))
				val = yed_new_false();
			else if (yed_is_null(cur_value))
				val = yed_new_null();
			/* Note assignment */
			else if (JSON_INTEGER == (type = yed_value_type(&cur_value, &value_ll, &value_d)))
				val = yed_new_integer(value_ll);
			else if (JSON_REAL == type)
				val = yed_new_real(value_d);
			else
				val = yed_new_string(cur_value.buf_addr, cur_value.len_used);
			return_code = yed_set_array(cur, val);
			if (-1 == return_code)
			{
				char	*errsrc, *errtmp;
				int	len, tmplen, errmsg_len;
				mval	src, dst;

				len = next_subsarray[next_subs_used - 1].len_used;
				errsrc = system_malloc(len);
				memcpy(errsrc, next_subsarray[next_subs_used - 1].buf_addr, len);
				src.mvtype = MV_STR;
				src.str.len = len;
				src.str.addr = errsrc;
				op_fnzwrite(FALSE, &src, &dst);	/* Convert to ZWRITE format to show control characters */
				errtmp = system_malloc(dst.str.len);
				memcpy(errtmp, dst.str.addr, dst.str.len);
				tmplen = dst.str.len;
				system_free(errsrc);
				len = cur_value.len_used;
				errsrc = system_malloc(len);
				memcpy(errsrc, cur_value.buf_addr, len);
				src.mvtype = MV_STR;
				src.str.len = len;
				src.str.addr = errsrc;
				op_fnzwrite(FALSE, &src, &dst); /* Convert to ZWRITE format to show control characters */
				errmsg_len = varname->len_used + tmplen + dst.str.len + 37;	/* 37 for string literals & NUL */
				errmsg = system_malloc(errmsg_len);
				SNPRINTF(errmsg, errmsg_len, "variable = %.*s : subscript = %.*s : data = %.*s",
					varname->len_used, varname->buf_addr, tmplen, errtmp, dst.str.len, dst.str.addr);
				system_free(errsrc);
				system_free(errtmp);
				status = ERR_JANSSONENCODEERROR;
				break;
			}
			cur_subs_used = next_subs_used;
			yed_copy_subs(cur_subsarray, next_subsarray, cur_subs_used);
		}
		assert((0 <= cur_subs_used) && (YDB_MAX_SUBS >= cur_subs_used));
		/* Note assignment */
		if (YDB_OK != (status = yed_node_next(varname, cur_subs_used, cur_subsarray, &next_subs_used, next_subsarray)))
			break;
	}
	if ((YDB_OK == status) && (NULL != ret_subs_used))
	{	/* If this isn't the top level call to this function, update the return subsarray for the calling function */
		*ret_subs_used = cur_subs_used;
		yed_copy_subs(ret_subsarray, cur_subsarray, cur_subs_used);
	}
	return status;
}

/*
 * Tests if the subscript level fits the pattern of a JSON array: its first subscript is 0, the next is 1, and so on,
 * each an integer 1 more than the one before, until the level ends, with no "" or string subscript after the integers.
 * Sets status to YDB_OK or to what ydb_subscript_next_s() or ydb_subscript_previous_s() returned if it failed, in which
 * case it returns FALSE. Unless it fails, it leaves the level's
 * subscript at the first node at that level.
 */
STATICFNDEF boolean_t yed_array_test(const ydb_buffer_t *varname, int order_subs_used, ydb_buffer_t *order_subsarray,
				int *status)
{
	long long	prev_value_ll, value_ll;
	boolean_t	is_array;

	*status = YDB_OK;
	if (!yed_is_integer(order_subsarray[order_subs_used - 1], &value_ll) || (0 != value_ll))
		return FALSE;
	prev_value_ll = value_ll;
	while (YDB_OK ==	/* Note assignment */
		(*status = yed_subscript_next(varname, order_subs_used, order_subsarray)))
	{
		if (!yed_is_integer(order_subsarray[order_subs_used - 1], &value_ll) || ((prev_value_ll + 1) != value_ll))
			break;
		prev_value_ll = value_ll;
	}
	/* YDB_ERR_NODEEND is not a real error - it means every subscript at the level up to its end or to a "" subscript
	 * fit the pattern
	 */
	is_array = (YDB_ERR_NODEEND == *status);
	if (!is_array && (YDB_OK != *status))
		return FALSE;
	order_subsarray[order_subs_used - 1].len_used = 0;
	if (is_array)
	{	/* ydb_subscript_next_s() returns YDB_ERR_NODEEND for a "" subscript too, which follows the integers, and
		 * comes before any string, with GT.M null collation. So the level fits the pattern only if its last
		 * subscript is the last integer found above. ydb_subscript_previous_s() of "" returns the last subscript of
		 * the level, and YDB_ERR_NODEEND if that is "", as the level has at least the subscript 0.
		 */
		*status = yed_subscript_previous(varname, order_subs_used, order_subsarray);
		if (YDB_ERR_NODEEND == *status)
		{
			is_array = FALSE;
			*status = YDB_OK;
		} else if (YDB_OK != *status)
			return FALSE;
		else
			is_array = (yed_is_integer(order_subsarray[order_subs_used - 1], &value_ll) && (prev_value_ll == value_ll));
		order_subsarray[order_subs_used - 1].len_used = 0;
	}
	/* Reset the last subscript to the first node at this level */
	*status = yed_subscript_next(varname, order_subs_used, order_subsarray);
	return (is_array && (YDB_OK == *status));
}

/*
 * Tests if buff is a canonical M number, with val_iscan(), the test M uses to decide whether a subscript is stored as a
 * number or a string, which also limits a canonical number to 18 significant digits and to the range of M numbers. Of
 * the values without a NUL prefix, only a canonical number is written as a JSON number, and only a JSON string that is
 * a canonical number needs a NUL prefix, since M doesn't tell the string "12" from the number 12.
 */
inline boolean_t yed_is_canonical(ydb_buffer_t buff)
{
	mval	value;

	value.mvtype = MV_STR;
	value.str.addr = buff.buf_addr;
	value.str.len = buff.len_used;
	return val_iscan(&value);
}

/*
 * Tests if buff is a canonical M integer that fits in a long long, and sets value.
 */
inline boolean_t yed_is_integer(ydb_buffer_t buff, long long *value)
{
	return (yed_is_canonical(buff) && yed_integer_value(buff, value));
}

/*
 * Returns the JSON type that ydb_encode_s() writes the M value in buff as:
 *	JSON_INTEGER - a canonical integer that fits in a long long, which Jansson stores exactly, or a JSON integer
 *		       that yed_decode_integer() stored after a NUL prefix as M numbers can't hold it; sets value_ll
 *	JSON_REAL    - any other canonical number or a JSON real that yed_decode_real() stored after a NUL prefix as M
 *		       numbers can't hold it; sets value_d
 *	JSON_STRING  - anything else. A canonical number after a NUL prefix is a JSON string, which yed_decode_string()
 *		       stored with the prefix so it isn't written back as a number; the prefix is removed from buff.
 * A real that needs more than YED_PRECISION significant digits or is subnormal sets yed_full_precision for
 * yed_encode_json(). buff must have room for a NUL after its value, which is written there to convert a number.
 */
STATICFNDEF json_type yed_value_type(ydb_buffer_t *buff, long long *value_ll, double *value_d)
{
	ydb_buffer_t	number;
	boolean_t	prefix;

	number = *buff;
	prefix = ((0 < number.len_used) && (YED_NUL == number.buf_addr[0]));
	if (prefix)
	{
		number.buf_addr++;
		number.len_used--;
	}
	if (!yed_is_canonical(number))
	{
		if (prefix && yed_is_prefixed_integer(number, value_ll))
			return JSON_INTEGER;
		if (prefix && yed_is_prefixed_real(number, value_d))
			return JSON_REAL;
		return JSON_STRING;
	}
	if (prefix)
	{
		*buff = number;
		return JSON_STRING;
	}
	if (yed_integer_value(number, value_ll))
		return JSON_INTEGER;
	number.buf_addr[number.len_used] = YED_NUL;
	*value_d = yed_strtod(number.buf_addr);
	if (YED_PRECISION < yed_significant_digits(number))
		yed_full_precision = TRUE;
	return JSON_REAL;
}

/*
 * Tests if buff, a number without a decimal exponent, is an integer that fits in a long long, and sets value. buff must
 * have room for a NUL after its value, which strtoll() needs.
 */
STATICFNDEF boolean_t yed_integer_value(ydb_buffer_t buff, long long *value)
{
	if (NULL != memchr(buff.buf_addr, '.', buff.len_used))
		return FALSE;
	buff.buf_addr[buff.len_used] = YED_NUL;
	errno = 0;
	*value = STRTOLL(buff.buf_addr, NULL, 10);
	return (ERANGE != errno);
}

/*
 * Returns the number of significant digits in the canonical M number in buff: the digits after any sign and leading
 * zeros and before any trailing zeros, which only an integer has.
 */
STATICFNDEF inline int yed_significant_digits(ydb_buffer_t buff)
{
	char	*start, *end;
	int	digits = 0;

	start = buff.buf_addr;
	end = start + buff.len_used;
	if ((start < end) && ('-' == *start))
		start++;
	while ((start < end) && (('0' == *start) || ('.' == *start)))
		start++;
	while ((start < end) && ('0' == end[-1]))
		end--;
	for ( ; start < end; start++)
	{
		if ('.' != *start)
			digits++;
	}
	return digits;
}

/*
 * Tests if buff, the part of an M value after a NUL prefix, is a JSON integer that yed_decode_integer() stored there
 * because M numbers can't hold it: an optional minus sign, then digits without a leading zero, that fit in a long long.
 * Sets value.
 */
STATICFNDEF inline boolean_t yed_is_prefixed_integer(ydb_buffer_t buff, long long *value)
{
	int	i = 0;

	if ((i < buff.len_used) && ('-' == buff.buf_addr[i]))
		i++;
	if ((i >= buff.len_used) || ('0' == buff.buf_addr[i]))
		return FALSE;
	for ( ; i < buff.len_used; i++)
	{
		if (!ISDIGIT_ASCII(buff.buf_addr[i]))
			return FALSE;
	}
	return yed_integer_value(buff, value);
}

/*
 * Tests if buff, the part of an M value after a NUL prefix, is a JSON real that yed_decode_real() stored there because
 * M numbers can't hold it, and sets value: "-0.0" for a negative zero or exactly what yed_shortest_real() writes in
 * "%G" form for a double with an exponent below YED_M_EXP_MIN or above YED_M_EXP_MAX. Any other form of a number, such
 * as $char(0)_"1.50E+50", $char(0)_"1E+050", or $char(0)_"5E+10", isn't one yed_decode_real() stores, so it is written
 * as the string it is. A real that needs more than YED_PRECISION significant digits or is subnormal sets
 * yed_full_precision for yed_encode_json(). buff must have room for a NUL after its value, which strtod() needs.
 */
STATICFNDEF inline boolean_t yed_is_prefixed_real(ydb_buffer_t buff, double *value)
{
	char	number[MAX_NUM_SIZE], *exponent;
	int	len, power, digits;

	if (((STR_LIT_LEN(YED_JSON_NEGATIVE_ZERO) - 1) == buff.len_used) &&
		(0 == memcmp(buff.buf_addr, &YED_JSON_NEGATIVE_ZERO[1], buff.len_used)))
	{
		*value = -0.0;
		return TRUE;
	}
	/* yed_decode_real() writes each of these numbers with an exponent, in fewer than MAX_NUM_SIZE characters */
	if ((SIZEOF(number) <= buff.len_used) || (NULL == (exponent = memchr(buff.buf_addr, 'E', buff.len_used))))
		return FALSE;	/* Note assignment */
	buff.buf_addr[buff.len_used] = YED_NUL;
	*value = yed_strtod(buff.buf_addr);
	len = yed_shortest_real(*value, number, SIZEOF(number), TRUE);
	if ((len != buff.len_used) || (0 != memcmp(number, buff.buf_addr, len)))
		return FALSE;
	/* The exponent is the one yed_shortest_real() wrote, so it has at most 3 digits */
	power = ATOI(exponent + 1);
	if ((YED_M_EXP_MIN <= power) && (YED_M_EXP_MAX >= power))
		return FALSE;
	/* Count the digits before the exponent, where a decimal point follows the first digit if there are more */
	digits = (int)(exponent - buff.buf_addr) - (('-' == buff.buf_addr[0]) ? 1 : 0);
	if (1 < digits)
		digits--;
	/* A subnormal double can have fewer digits than YED_PRECISION, so 5e-324 would be 4.94065645841247e-324 */
	if ((YED_PRECISION < digits) || (FP_SUBNORMAL == fpclassify(*value)))
		yed_full_precision = TRUE;
	return TRUE;
}

/*
 * Rewrites, in place, each real in json, which Jansson wrote with YED_MAX_PRECISION significant digits, with the fewest
 * digits that convert back to the same double, unless that form is longer: 12345678901234560.0 is shorter than
 * 1.234567890123456e16. A real is a number outside a string that has a decimal point or an exponent, as Jansson writes
 * every real with one, even one with an integer value, such as 5000.0, and never writes an integer with one. The new
 * form is written the way Jansson writes a real: "%g", with ".0" added if it has neither, and no "+" or leading zeros
 * in the exponent. Returns the length of json after the rewrite.
 */
STATICFNDEF inline size_t yed_shorten_reals(char *json)
{
	char		*in, *out, *end, *src, *dst, number[MAX_NUM_SIZE];
	boolean_t	in_string = FALSE, real;
	int		len;

	for (in = out = json; YED_NUL != *in; )
	{
		if (in_string)
		{
			/* Copy an escaped character with its backslash, so an escaped quote doesn't end the string */
			if ('\\' == *in)
				*out++ = *in++;
			else if ('"' == *in)
				in_string = FALSE;
			*out++ = *in++;
			continue;
		}
		if ('"' == *in)
			in_string = TRUE;
		if (('-' != *in) && !ISDIGIT_ASCII(*in))
		{
			*out++ = *in++;
			continue;
		}
		for (real = FALSE, end = in; ('-' == *end) || ('+' == *end) || ('.' == *end) || ('e' == *end) ||
			ISDIGIT_ASCII(*end); end++)
			real = (real || ('.' == *end) || ('e' == *end));
		if (real)
		{
			/* Leave room in number for a ".0" */
			len = yed_shortest_real(yed_strtod(in), number, SIZEOF(number) - 2, FALSE);
			/* Write it the way Jansson does. "%g" writes an exponent with a sign and at least 2 digits, and
			 * it is never 0, so remove a "+" and any leading zeros.
			 */
			if ((NULL == memchr(number, '.', len)) && (NULL == memchr(number, 'e', len)))
			{
				number[len++] = '.';
				number[len++] = '0';
			}
			else if (NULL != (dst = memchr(number, 'e', len)))	/* Note assignment */
			{
				src = ++dst;
				if ('-' == *src)
					dst = ++src;
				else
					src++;
				while ('0' == *src)
					src++;
				memmove(dst, src, len - (src - number));
				len -= (int)(src - dst);
			}
			if (len < (end - in))
			{
				memcpy(out, number, len);
				out += len;
				in = end;
			}
		}
		while (in < end)
			*out++ = *in++;
	}
	*out = YED_NUL;
	return (size_t)(out - json);
}

/*
 * An empty JSON object or one whose keys are exactly 0 through n - 1 has a NUL prefix to disambiguate it from the
 * string "{}" when stored in M arrays. See note at yed_decode_constant() in ydb_decode_s.c.
 */
STATICFNDEF inline boolean_t yed_is_object(ydb_buffer_t buff)
{
	if (STR_LIT_LEN(YED_JSON_OBJECT) != buff.len_used)
		return FALSE;
	if (0 != MEMCMP_LIT(buff.buf_addr, YED_JSON_OBJECT))
		return FALSE;
	return TRUE;
}

/*
 * An empty JSON array has a NUL prefix to disambiguate it from the string "[]" when stored in M arrays. See note at
 * yed_decode_constant() in ydb_decode_s.c.
 */
STATICFNDEF inline boolean_t yed_is_array(ydb_buffer_t buff)
{
	if (STR_LIT_LEN(YED_JSON_ARRAY) != buff.len_used)
		return FALSE;
	if (0 != MEMCMP_LIT(buff.buf_addr, YED_JSON_ARRAY))
		return FALSE;
	return TRUE;
}

/*
 * The JSON true type has a NUL prefix to disambiguate it from the string "true" when stored in M arrays. See note at
 * yed_decode_constant() in ydb_decode_s.c.
 */
STATICFNDEF inline boolean_t yed_is_true(ydb_buffer_t buff)
{
	if (STR_LIT_LEN(YED_JSON_TRUE) != buff.len_used)
		return FALSE;
	if (0 != MEMCMP_LIT(buff.buf_addr, YED_JSON_TRUE))
		return FALSE;
	return TRUE;
}

/*
 * The JSON false type has a NUL prefix to disambiguate it from the string "false" when stored in M arrays. See note at
 * yed_decode_constant() in ydb_decode_s.c.
 */
STATICFNDEF inline boolean_t yed_is_false(ydb_buffer_t buff)
{
	if (STR_LIT_LEN(YED_JSON_FALSE) != buff.len_used)
		return FALSE;
	if (0 != MEMCMP_LIT(buff.buf_addr, YED_JSON_FALSE))
		return FALSE;
	return TRUE;
}

/*
 * The JSON null type has a NUL prefix to disambiguate it from the string "null" when stored in M arrays. See note at
 * yed_decode_constant() in ydb_decode_s.c.
 */
STATICFNDEF inline boolean_t yed_is_null(ydb_buffer_t buff)
{
	if (STR_LIT_LEN(YED_JSON_NULL) != buff.len_used)
		return FALSE;
	if (0 != MEMCMP_LIT(buff.buf_addr, YED_JSON_NULL))
		return FALSE;
	return TRUE;
}

STATICFNDEF inline boolean_t yed_is_descendant_of(int subs_used, const ydb_buffer_t *subsarray,
		int next_subs_used, ydb_buffer_t *next_subsarray)
{
	if (subs_used > next_subs_used)
		return FALSE;
	for (int i = 0; i < subs_used; i++)
	{
		if (subsarray[i].len_used != next_subsarray[i].len_used)
			return FALSE;
		if (strncmp(subsarray[i].buf_addr, next_subsarray[i].buf_addr, subsarray[i].len_used))
			return FALSE;
	}
	if (subs_used == next_subs_used)	/* null subscripts must be enabled, so not actually a descendant */
		return FALSE;
	return TRUE;
}

STATICFNDEF inline boolean_t yed_same_node_next(int cur_subs_used, const ydb_buffer_t *cur_subsarray,
		int next_subs_used, ydb_buffer_t *next_subsarray)
{
	if (cur_subs_used != next_subs_used)
		return FALSE;
	for (int i = 0; i < cur_subs_used; i++)
	{
		if (cur_subsarray[i].len_used != next_subsarray[i].len_used)
			return FALSE;
		if (strncmp(cur_subsarray[i].buf_addr, next_subsarray[i].buf_addr, cur_subsarray[i].len_used))
			return FALSE;
	}
	return TRUE;
}

/*
 * Returns the name of the node at varname and the first subs_used subscripts in subsarray, in ZWRITE format, e.g.
 * x("a",1), in memory that the caller must free. A subscript that is a canonical number is written as it is, and
 * format2zwr() quotes any other.
 */
STATICFNDEF inline char *yed_node_name(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray)
{
	char	*name, *end;
	int	i, len, size;

	size = varname->len_used + 2;	/* 2 for the closing parenthesis and the NUL */
	for (i = 0; i < subs_used; i++)
		size += ZWR_EXP_RATIO(subsarray[i].len_used) + 1;	/* 1 for the opening parenthesis or a comma */
	name = system_malloc(size);
	memcpy(name, varname->buf_addr, varname->len_used);
	end = name + varname->len_used;
	for (i = 0; i < subs_used; i++)
	{
		*end++ = (0 == i) ? '(' : ',';
		if (yed_is_canonical(subsarray[i]))
		{
			len = subsarray[i].len_used;
			memcpy(end, subsarray[i].buf_addr, len);
		} else
		{
			len = ZWR_EXP_RATIO(subsarray[i].len_used);
			format2zwr((sm_uc_ptr_t)subsarray[i].buf_addr, subsarray[i].len_used, (unsigned char *)end, &len);
		}
		end += len;
	}
	if (0 < subs_used)
		*end++ = ')';
	*end = YED_NUL;
	return name;
}

/*
 * Called by json_dump_callback() for each piece of the JSON it writes. Appends the piece to the buffer in data, which
 * is a yed_dump_t, and when the buffer has no room for it and a NUL after it, makes the buffer at least twice as long,
 * so it is grown only a few times. A piece longer than that gets room for itself and YED_DUMP_SIZE bytes more, for the
 * pieces after it, such as the quote that ends a long string. realloc() can grow the buffer where it is, without
 * copying it, when the memory after it is free. If realloc() fails, the buffer is left as it was, the size and errno
 * are saved for yed_encode_json() to report, and it returns -1, which has json_dump_callback() stop and return -1,
 * except for the key of an object, which Jansson leaves out before it goes on with the rest of the JSON.
 */
STATICFNDEF int yed_dump_append(const char *piece, size_t len, void *data)
{
	yed_dump_t	*dump = data;
	intrpt_state_t	prev_intrpt_state;
	char		*buf;
	size_t		size;
	int		save_errno;

	if ((dump->used + len) >= dump->size)
	{
		size = MAX(2 * dump->size, dump->used + len + YED_DUMP_SIZE);
		DEFER_INTERRUPTS(INTRPT_IN_FUNC_WITH_MALLOC, prev_intrpt_state);
		buf = realloc(dump->buf, size);
		save_errno = errno;
		ENABLE_INTERRUPTS(INTRPT_IN_FUNC_WITH_MALLOC, prev_intrpt_state);
		if (NULL == buf)
		{
			dump->failed_size = size;
			dump->failed_errno = save_errno;
			return -1;
		}
		dump->buf = buf;
		dump->size = size;
	}
	memcpy(dump->buf + dump->used, piece, len);
	dump->used += len;
	return 0;
}
