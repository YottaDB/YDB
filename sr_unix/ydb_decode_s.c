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

#include <dlfcn.h>
#include <locale.h>
#include <math.h>

#include "libyottadb_int.h"
#include "ydb_encode_decode.h"
#include "op_zyencode_zydecode.h"		/* for zydecode_glvn_ptr */
#include "zyencode_zydecode_def.h"		/* for yed_done_after_zgoto() */
#include "dlopen_handle_array.h"
#include "namelook.h"
#include "deferred_events_queue.h"
#include "real_len.h"		/* for COPY_DLLERR_MSG() */
#include "fgncal.h"		/* for COPY_DLLERR_MSG() */

GBLREF	volatile int4		outofband;
GBLREF	zydecode_glvn_ptr	dglvnp;
GBLREF	ydb_buffer_t		zydecode_subs[];

/* Jansson function pointers, set by yed_dl_load(), that ydb_encode_s.c also uses */
GBLDEF	json_t		*(*yed_new_object)(void),
			*(*yed_new_array)(void),
			*(*yed_new_string)(const char *, size_t),
			*(*yed_new_integer)(long long),
			*(*yed_new_real)(double),
			*(*yed_new_true)(void),
			*(*yed_new_false)(void),
			*(*yed_new_null)(void);
GBLDEF	int		(*yed_dump_json)(const json_t *, json_dump_callback_t, void *, size_t);
GBLDEF	int		(*yed_set_object)(json_t *, const char *, json_t *),
			(*yed_set_array)(json_t *, json_t *);

/* Jansson function pointers, set by yed_dl_load(), that only this file uses */
STATICDEF	json_t		*(*yed_load_json)(const char *, size_t, size_t, json_error_t *),
				*(*yed_obj_next_value)(void *),
				*(*yed_get_arr_value)(const json_t *, size_t);
STATICDEF	void		*(*yed_get_obj_iter)(json_t *),
				*(*yed_obj_iter_next)(json_t *, void *),
				(*yed_object_delete)(json_t *);
STATICDEF	const char	*(*yed_obj_next_key)(void *),
				*(*yed_get_string_value)(const json_t *);
STATICDEF	size_t		(*yed_get_arr_size)(const json_t *),
				(*yed_get_obj_size)(const json_t *);
STATICDEF	long long	(*yed_get_int_value)(const json_t *);
STATICDEF	double		(*yed_get_real_value)(const json_t *);

STATICDEF	ydb_var_types	decode_type;
STATICDEF	locale_t	yed_c_locale = (locale_t)0;	/* The C locale; see yed_dl_load() */
/* What yed_decode_json() allocates, here and not in its frame, so that yed_done_after_zgoto() can free it */
STATICDEF	json_t		*yed_decode_tree;	/* The Jansson tree of the JSON */

STATICFNDCL	inline int		yed_set(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
						const ydb_buffer_t *value);
STATICFNDCL	inline void		yed_decode_free(void);
STATICFNDCL	inline boolean_t	yed_is_array_like(json_t *jansson_object);
STATICFNDCL	int			yed_decode_object(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray,
						json_t *jansson_object);
STATICFNDCL	int			yed_decode_array(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray,
						json_t *jansson_object);
STATICFNDCL	int			yed_decode_string(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray,
						json_t *jansson_object);
STATICFNDCL	int			yed_decode_integer(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray,
						json_t *jansson_object);
STATICFNDCL	int			yed_decode_real(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray,
						json_t *jansson_object);
STATICFNDCL	inline int		yed_decode_constant(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray,
						json_type type);
STATICFNDCL	inline void		yed_canonical_number(ydb_buffer_t *buff);

/*
 * Routine to decode a formatted string in to a local or global
 *
 * Parameters:
 *   varname    - Gives name of local or global variable
 *   subs_used	- Count of subscripts already setup for destination array (subtree root)
 *   subsarray	- an array of "subs_used" subscripts
 *   format	- Format of string to be decoded (currently always "JSON" and ignored - for future use)
 *   value	- Value to be decoded and set into local/global
 *
 *  NOTE: Caller of ydb_decode_s() must supply a pointer to a non-empty ydb_string_t struct for the value argument
 *	  value->address must not be NULL, it must be a pointer to a valid JSON string
 *	  value->length must not be 0, it must be set to the length of the JSON string (not including the trailing NUL byte)
 *	  The caller is responsible for freeing the memory at value->address if it had allocated such on the heap
 */
int ydb_decode_s(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray,
			const char *format, const ydb_string_t *value)
{
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	VERIFY_NON_THREADED_API;	/* Clears a global variable "caller_func_is_stapi" set by SimpleThreadAPI caller
					 * so needs to be first invocation after SETUP_THREADGBL_ACCESS to avoid any error
					 * scenarios from not resetting this global variable even though this function returns.
					 */
	return yed_decode_json(varname, subs_used, subsarray, format, value, FALSE);
}

/*
 * Decodes the JSON string in value in to the local or global variable named by varname, subs_used, and subsarray.
 * format is currently ignored, but may be used in the future to select a variant of JSON. ydb_decode_s() calls this
 * function with m_command FALSE, and op_zydecode() calls it with m_command TRUE. YED_INIT and YED_DONE start and end it
 * as each caller needs, and each return after YED_INIT runs YED_DONE first, as any return added later must.
 */
int yed_decode_json(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray, const char *format,
			const ydb_string_t *value, boolean_t m_command)
{
	ydb_buffer_t	cur_subsarray[YDB_MAX_SUBS] = {0};
	boolean_t	error_encountered;
	json_error_t	jansson_error;
	int		decode_svn_index, i, key_size, status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	YED_INIT(LYDB_RTN_DECODE, m_command);	/* Note: macro could return in case of errors */
	assert(NULL == yed_decode_tree);	/* No decode can start while another runs */
	ESTABLISH_NORET(ydb_simpleapi_ch, error_encountered);
	if (error_encountered)
	{
		yed_decode_free();
		REVERT;
		YED_DONE(m_command);
		return ((ERR_TPRETRY == SIGNAL) ? YDB_TP_RESTART : -(TREF(ydb_error_code)));
	}
	/* Check if an outofband action that might care about has popped up */
	if (outofband)
		outofband_action(FALSE);
	/* Do some validation */
	VALIDATE_VARNAME(varname, subs_used, FALSE, LYDB_RTN_DECODE, -1, decode_type, decode_svn_index);
	if (NULL == value)
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
			LEN_AND_LIT("NULL value"), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
	if (NULL == value->address)
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
			LEN_AND_LIT("NULL value->address"), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
	if (0 == value->length)
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
			LEN_AND_LIT("0 value->length"), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
	for (i = 0; i < subs_used; i++)
	{
		if (subsarray[i].len_alloc < subsarray[i].len_used)
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
				LEN_AND_LIT("len_alloc < len_used for at least 1 subscript in subsarray"),
				LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
		if ((0 != subsarray[i].len_used) && (NULL == subsarray[i].buf_addr))
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
				LEN_AND_LIT("len_used is non-zero and buf_addr is NULL for at least 1 subscript in subsarray"),
				LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
	}
	if (!yed_dl_complete)
		yed_dl_load((char *)LYDBRTNNAME(LYDB_RTN_DECODE));
	yed_decode_tree = yed_load_json(value->address, value->length, 0, &jansson_error);
	if (NULL == yed_decode_tree)
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_JANSSONINVALIDJSON, 4,
			LEN_AND_STR(jansson_error.text), LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
	if (LYDB_VARREF_GLOBAL == decode_type)
		if (m_command)	/* ZYDECODE: the command's global gives the key size */
			key_size = dglvnp->gblp[0]->s_gv_cur_region->max_key_size;
		else
			key_size = MAX_KEY_SZ;
	else
		key_size = YDB_MAX_STR;
	/* No subscript is copied, as ydb_set_s() only reads them. Each of the caller's stays in its buffer, with its
	 * own len_alloc, so ydb_set_s() checks it as it would in a call from the caller. Each JSON key stays in the
	 * Jansson tree, and each array index is in a buffer of the yed_decode_array() call that writes it, and
	 * len_alloc is the limit that yed_decode_object() and yed_decode_array() check those against.
	 */
	for (i = 0; YDB_MAX_SUBS > i; i++)
	{
		if (i < subs_used)
			cur_subsarray[i] = subsarray[i];
		else
			cur_subsarray[i].len_alloc = key_size;
	}
	/* Jansson only allows an object or an array as the enclosing data type by default */
	if (JSON_ARRAY == yed_decode_tree->type)	/* array */
		status = yed_decode_array(varname, subs_used, cur_subsarray, yed_decode_tree);
	else	/* object */
		status = yed_decode_object(varname, subs_used, cur_subsarray, yed_decode_tree);
	yed_decode_free();
	REVERT;
	assert(ENCODE_DECODE_IS_CALLER);	/* The last SimpleAPI call made ydb_decode_s() active again */
	YED_DONE(m_command);
	return status;
}

/* Frees what yed_decode_json() allocated */
STATICFNDEF inline void yed_decode_free(void)
{
	yed_object_decref(yed_decode_tree);
	yed_decode_tree = NULL;
}

/* A ZGOTO out of a trigger that ZYDECODE fired can skip the rest of yed_decode_json() and op_zydecode() (see
 * END_ZYDECODE_IF_ABANDONED in zyencode_zydecode_def.h), so free what they allocated, and do what YED_DONE does for an M command.
 * This is a function, and not part of that macro, as only code in this file can free what yed_decode_json() allocated.
 */
void yed_done_after_zgoto(void)
{
	int	i;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	yed_decode_free();
	for (i = 0; YDB_MAX_SUBS > i; i++)	/* The subscripts of op_zydecode() */
		if (NULL != zydecode_subs[i].buf_addr)
			YDB_FREE_BUFFER(&zydecode_subs[i]);
	YED_DONE(TRUE);
}

/*
 * ydb_decode_s() sets each node with ydb_set_s(), through this function, which makes it the active routine again after
 * each call. A SimpleAPI call added to this file needs a function like this one, and its name in the lists of these
 * functions in the comments before ENCODE_DECODE_IS_CALLER and LIBYOTTADB_INIT2 in libyottadb_int.h.
 */
STATICFNDEF inline int yed_set(const ydb_buffer_t *varname, int subs_used, const ydb_buffer_t *subsarray, const ydb_buffer_t *value)
{
	int	status;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(LYDB_RTN_DECODE == TREF(libyottadb_active_rtn));
	status = ydb_set_s(varname, subs_used, subsarray, value);
	YED_ACTIVE_AGAIN(LYDB_RTN_DECODE);
	return status;
}

/*
 * Tests if a JSON object needs $char(0)_"{}" stored at its node to come back out of ydb_encode_s() as an object. An
 * empty object has no nodes under it, so nothing else would show it was there. An object whose keys are exactly 0
 * through n - 1 has the nodes of an array, which yed_array_test() would take for one. Since JSON object keys are
 * unique, its keys are exactly 0 through n - 1 if each is an integer from 0 through n - 1. An object with a "" key
 * needs nothing. If the "" key's value is a scalar, the object's node holds it, and ydb_encode_s() writes a node that
 * has a value and nodes under it as an object. If that value is an object or array, yed_decode_object() stores it under
 * a null subscript, which ydb_encode_s() writes as the "" key, and as a null subscript is not an integer, the node is
 * written as an object. If an object's only key is "" and that key's value is a scalar, the object comes back as the
 * scalar below the top, as nothing else shows it was there. At the top, where ydb_encode_s() always writes an object or
 * array, it writes a scalar as the "" key, so the object comes back as it was.
 */
STATICFNDEF inline boolean_t yed_is_array_like(json_t *jansson_object)
{
	void		*iterator;
	const char	*key;
	ydb_buffer_t	key_buffer;
	long long	value;
	size_t		size, key_len;
	char		digits[MAX_DIGITS_IN_INT8 + 1];

	size = yed_get_obj_size(jansson_object);
	for (iterator = yed_get_obj_iter(jansson_object); NULL != iterator; iterator = yed_obj_iter_next(jansson_object, iterator))
	{
		key = yed_obj_next_key(iterator);
		key_len = strlen(key);
		/* A key longer than any long long can't be an integer, and its length might not fit in len_used */
		if (MAX_DIGITS_IN_INT8 < key_len)
			return FALSE;
		/* yed_is_integer() writes a NUL after the number, so give it a copy of the key, not Jansson's own */
		memcpy(digits, key, key_len);
		key_buffer.len_used = (unsigned int)key_len;
		key_buffer.len_alloc = SIZEOF(digits);
		key_buffer.buf_addr = digits;
		if (!yed_is_integer(key_buffer, &value) || (0 > value) || (size <= (size_t)value))
			return FALSE;
	}
	return TRUE;
}

STATICFNDEF int yed_decode_object(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray, json_t *jansson_object)
{
	void		*iterator;
	json_t		*value;
	int		cur_subs_used, status = YDB_OK;
	size_t		str_size;
	const char	*root, *key;

	root = "";	/* The JSON key that holds either the value of an M node that also has nodes under it or the
			 * nodes under a null subscript, which ydb_encode_s() writes as this key too
			 */
	if (yed_is_array_like(jansson_object))
	{	/* Store $char(0)_"{}" at the node of an object that would come back as nothing or as an array */
		status = yed_decode_constant(varname, subs_used, subsarray, JSON_OBJECT);
		if (YDB_OK != status)
			return status;
	}
	iterator = yed_get_obj_iter(jansson_object);
	while (NULL != iterator)
	{
		cur_subs_used = subs_used;
		key = yed_obj_next_key(iterator);
		value = yed_obj_next_value(iterator);
		if (0 != strcmp(key, root))	/* If this is the value that shares a variable name
						 * and subscripts with the subtree, we don't want to
						 * add an empty string ("") subscript.
						 */
		{
			if (YDB_MAX_SUBS == cur_subs_used)
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_MAXNRSUBSCRIPTS);
			str_size = strlen(key);
			if (subsarray[cur_subs_used].len_alloc < str_size)
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
					LEN_AND_LIT("buf_addr is too small for at least 1 key in JSON input"),
					LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
			else
			{
				subsarray[cur_subs_used].len_used = str_size;
				subsarray[cur_subs_used].buf_addr = (char *)key;
				cur_subs_used++;
			}
		}
		else if ((JSON_OBJECT == value->type) || (JSON_ARRAY == value->type))
		{	/* At the object's node, the members of an object or array under the "" key would be mixed with the
			 * object's other keys, and the $char(0)_"{}" or $char(0)_"[]" of an empty one would be taken for
			 * the node's own, so store it under a null subscript, which ydb_encode_s() writes as the "" key.
			 * Where null subscripts aren't allowed, ydb_set_s() issues LVNULLSUBS or NULSUBSC.
			 */
			if (YDB_MAX_SUBS == cur_subs_used)
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_MAXNRSUBSCRIPTS);
			subsarray[cur_subs_used].len_used = 0;
			cur_subs_used++;
		}
		switch (value->type)
		{
			case JSON_OBJECT:	/* object */
				status = yed_decode_object(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_ARRAY:	/* array */
				status = yed_decode_array(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_STRING:	/* string */
				status = yed_decode_string(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_INTEGER:	/* integer */
				status = yed_decode_integer(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_REAL:		/* real */
				status = yed_decode_real(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_TRUE:		/* true */
				status = yed_decode_constant(varname, cur_subs_used, subsarray, JSON_TRUE);
				break;
			case JSON_FALSE:	/* false */
				status = yed_decode_constant(varname, cur_subs_used, subsarray, JSON_FALSE);
				break;
			default:		/* null */
				status = yed_decode_constant(varname, cur_subs_used, subsarray, JSON_NULL);
		}
		if (YDB_OK != status)
			break;
		iterator = yed_obj_iter_next(jansson_object, iterator);
	}
	return status;
}

STATICFNDEF int yed_decode_array(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray, json_t *jansson_object)
{
	json_t	*value;
	int	cur_subs_used, len, status = YDB_OK;
	size_t	array_size;
	char	subscript[MAX_DIGITS_IN_INT8];

	array_size = yed_get_arr_size(jansson_object);
	/* An empty array has no nodes under it, so store $char(0)_"[]" at its own node */
	if (0 == array_size)
		return yed_decode_constant(varname, subs_used, subsarray, JSON_ARRAY);
	if (YDB_MAX_SUBS == subs_used)
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_MAXNRSUBSCRIPTS);
	for (size_t i = 0; i < array_size; i++)
	{
		cur_subs_used = subs_used;
		/*
		 * Write the index, which is this level's subscript, in this call's own buffer. An index longer than the
		 * limit in len_alloc issues an error, as a JSON key does in yed_decode_object().
		 *
		 * The limit is YDB_MAX_STR bytes for a local and MAX_KEY_SZ for a global if not called by
		 * op_zydecode(), both of which allow any index, as a size_t has at most MAX_DIGITS_IN_INT8 digits. For
		 * a global, if called by op_zydecode(), it is only the region's key size, which can be as small as 3
		 * bytes. The key also holds the global's name, the subscripts before this one, and a delimiter after
		 * each, so ydb_set_s() usually issues GVSUBOFLOW for an earlier element before the index outgrows the
		 * limit. But a key holds a number in about half as many bytes as it has digits, so with enough
		 * elements, an index can still fit in the key and be over the limit.
		 */
		len = (int)(i2ascl((uchar_ptr_t)subscript, i) - (uchar_ptr_t)subscript);
		if (subsarray[cur_subs_used].len_alloc < len)
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
				LEN_AND_LIT("buf_addr is too small for at least 1 array index in JSON input"),
				LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
		subsarray[cur_subs_used].buf_addr = subscript;
		subsarray[cur_subs_used].len_used = len;
		cur_subs_used++;
		value = yed_get_arr_value(jansson_object, i);
		switch (value->type)
		{
			case JSON_OBJECT:	/* object */
				status = yed_decode_object(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_ARRAY:	/* array */
				status = yed_decode_array(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_STRING:	/* string */
				status = yed_decode_string(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_INTEGER:	/* integer */
				status = yed_decode_integer(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_REAL:		/* real */
				status = yed_decode_real(varname, cur_subs_used, subsarray, value);
				break;
			case JSON_TRUE:		/* true */
				status = yed_decode_constant(varname, cur_subs_used, subsarray, JSON_TRUE);
				break;
			case JSON_FALSE:	/* false */
				status = yed_decode_constant(varname, cur_subs_used, subsarray, JSON_FALSE);
				break;
			default:		/* null */
				status = yed_decode_constant(varname, cur_subs_used, subsarray, JSON_NULL);
		}
		if (YDB_OK != status)
			break;
	}
	return status;
}

STATICFNDEF int yed_decode_string(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray, json_t *jansson_object)
{
	const char	*value;
	ydb_buffer_t	value_buffer = {0};
	boolean_t	prefix = FALSE;
	int		record_size;
	size_t		value_len;
	char		number[MAX_NUM_SIZE];

	value = yed_get_string_value(jansson_object);
	assert(NULL != value);	/* This function should only be called if jansson_object was previously confirmed to be a string */
	value_len = strlen(value);
	if ((LYDB_VARREF_GLOBAL == decode_type) && yed_m_command)	/* yed_m_command is TRUE if called by op_zydecode() */
		record_size = dglvnp->gblp[0]->s_gv_cur_region->max_rec_size;
	else
		record_size = YDB_MAX_STR;
	/* Store the length in len_used, an unsigned int, only once it is known to fit in a record. A JSON string that
	 * is a canonical number needs one more byte, for the NUL prefix that keeps it a string.
	 */
	if ((size_t)record_size >= value_len)
	{
		value_buffer.len_used = (unsigned int)value_len;
		value_buffer.len_alloc = value_buffer.len_used + 1;	/* Add 1 for the NUL */
		value_buffer.buf_addr = (char *)value;
		prefix = yed_is_canonical(value_buffer);
	}
	if ((size_t)record_size < (value_len + prefix))
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_PARAMINVALID, 4,
			LEN_AND_LIT("Size for string value is > max string size in JSON input"),
			LEN_AND_STR(LYDBRTNNAME(LYDB_RTN_DECODE)));
	if (prefix)
	{	/* Prepend a NUL to encode a JSON string that matches a canonical number. A canonical number has fewer
		 * than MAX_NUM_SIZE characters, the space n2s() reserves for one, so it fits in number after the NUL.
		 */
		assert(value_len < SIZEOF(number));
		number[0] = YED_NUL;
		memcpy(&number[1], value, value_len);
		value_buffer.len_used++;
		value_buffer.len_alloc = SIZEOF(number);
		value_buffer.buf_addr = number;
	}
	return yed_set(varname, subs_used, subsarray, &value_buffer);
}

/*
 * Converts the number in buff, in place, to the canonical M number with the same value, as the unary + operator does in
 * M, e.g. 4.2E-05 to .000042, and updates len_used: s2n() converts the string to a number, keeping its first
 * YED_M_DIGITS significant digits and expanding any exponent, and MV_FORCE_STR() writes the canonical string for that
 * number, which n2s() does in the stringpool. The string is copied out of the stringpool to buff, since the ydb_set_s()
 * that stores it could garbage collect the stringpool first. The number must be inside the range of M numbers, as s2n()
 * issues NUMOFLOW for one that is too large.
 */
STATICFNDEF inline void yed_canonical_number(ydb_buffer_t *buff)
{
	mval	number, *numberp = &number;

	numberp->mvtype = MV_STR;
	numberp->str.addr = buff->buf_addr;
	numberp->str.len = buff->len_used;
	s2n(numberp);
	numberp->mvtype &= ~MV_STR;
	MV_FORCE_STR(numberp);
	assert(numberp->str.len <= buff->len_alloc);
	memcpy(buff->buf_addr, numberp->str.addr, numberp->str.len);
	buff->len_used = numberp->str.len;
}

STATICFNDEF int yed_decode_integer(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray, json_t *jansson_object)
{
	long long	value;
	ydb_buffer_t	value_buffer;
	char		buffer[MAX_NUM_SIZE];

	value = yed_get_int_value(jansson_object);
	value_buffer.len_alloc = MAX_NUM_SIZE - 1;	/* Jansson uses long long to store integers */
	value_buffer.buf_addr = (char *)&buffer[1];
	value_buffer.len_used = SNPRINTF(value_buffer.buf_addr, value_buffer.len_alloc, "%lld", value);
	/* "%lld" writes a canonical M number if it has at most YED_M_DIGITS digits. A long long can have one more, and
	 * one with more than YED_M_DIGITS significant digits isn't a canonical number, as M numbers can't hold it
	 * exactly. Store that one as it is, after a NUL prefix; see the note at yed_decode_constant().
	 */
	if (((YED_M_DIGITS + ((0 > value) ? 1 : 0)) < value_buffer.len_used) && !yed_is_canonical(value_buffer))
	{
		buffer[0] = YED_NUL;
		value_buffer.buf_addr = (char *)&buffer[0];
		value_buffer.len_used++;
		value_buffer.len_alloc++;
	}
	return yed_set(varname, subs_used, subsarray, &value_buffer);
}

STATICFNDEF int yed_decode_real(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray, json_t *jansson_object)
{
	double		value;
	ydb_buffer_t	value_buffer;
	char		buffer[MAX_NUM_SIZE], *exponent;
	int		len, power;

	value = yed_get_real_value(jansson_object);
	if ((0 == value) && signbit(value))
	{	/* M has no negative zero, so store it after a NUL prefix; see the note at yed_decode_constant() */
		value_buffer.len_alloc = SIZEOF(YED_JSON_NEGATIVE_ZERO);
		value_buffer.len_used = STR_LIT_LEN(YED_JSON_NEGATIVE_ZERO);
		value_buffer.buf_addr = YED_JSON_NEGATIVE_ZERO;
		return yed_set(varname, subs_used, subsarray, &value_buffer);
	}
	/* Write it after a NUL prefix, in "%G" form, as s2n() only reads an exponent after an upper case "E" */
	buffer[0] = YED_NUL;
	len = yed_shortest_real(value, &buffer[1], SIZEOF(buffer) - 1, TRUE);
	/* A number outside the range of M numbers, which "%G" always writes with an exponent, is stored as it is, after
	 * the NUL prefix; see the note at yed_decode_constant(). Any other is converted to a canonical M number.
	 */
	exponent = memchr(&buffer[1], 'E', len);
	/* Note assignment */
	if ((NULL != exponent) && ((YED_M_EXP_MIN > (power = ATOI(exponent + 1))) || (YED_M_EXP_MAX < power)))
	{
		value_buffer.len_alloc = SIZEOF(buffer);
		value_buffer.len_used = len + 1;
		value_buffer.buf_addr = &buffer[0];
	}
	else
	{
		value_buffer.len_alloc = SIZEOF(buffer) - 1;
		value_buffer.len_used = len;
		value_buffer.buf_addr = &buffer[1];
		yed_canonical_number(&value_buffer);
	}
	return yed_set(varname, subs_used, subsarray, &value_buffer);
}

/*
 * Writes value to buffer with the fewest significant digits that convert back to the same double, in "%G" form if upper
 * is TRUE ("1.5E+50") or "%g" form if it is FALSE ("1.5e+50"). Returns its length. It tries YED_PRECISION digits first,
 * then one more at a time, up to YED_MAX_PRECISION, which always converts back. Trying YED_PRECISION first also finds a
 * shorter form, since "%g" drops trailing zeros: 0.1 with 15 digits is 0.100000000000000, which it writes as 0.1. A
 * subnormal double, one smaller than DBL_MIN, can have less precision than YED_PRECISION digits, so its 15 digit form
 * need not end in zeros even when a shorter form converts back to it. So for a subnormal double it starts at 1 digit
 * instead.
 */
int yed_shortest_real(double value, char *buffer, int size, boolean_t upper)
{
	int		precision, len;
	locale_t	locale = (locale_t)0;

	/* Switch to the C locale, so that SNPRINTF() writes a decimal point */
	if ((locale_t)0 != yed_c_locale)
		locale = uselocale(yed_c_locale);
	precision = (FP_SUBNORMAL == fpclassify(value)) ? 1 : YED_PRECISION;
	for ( ; ; precision++)
	{
		len = SNPRINTF(buffer, size, upper ? "%.*G" : "%.*g", precision, value);
		assert((0 < len) && (len < size));
		if ((YED_MAX_PRECISION == precision) || (value == yed_strtod(buffer)))
			break;
	}
	if ((locale_t)0 != locale)
		uselocale(locale);
	return len;
}

/*
 * Converts str to a double, reading a decimal point whatever LC_NUMERIC the program has set; see yed_dl_load().
 */
double yed_strtod(const char *str)
{
	return ((locale_t)0 != yed_c_locale) ? strtod_l(str, NULL, yed_c_locale) : strtod(str, NULL);
}

/*
 * Stores one of the YED_JSON_* constants at a node, for a JSON value that M has no way to hold as itself: an empty
 * object or one whose keys are exactly 0 through n - 1 (see yed_is_array_like()), an empty array, true, false, or null.
 * They are stored as $char(0)_"{}", $char(0)_"[]", $char(0)_"true", $char(0)_"false", and $char(0)_"null", so that M
 * can tell an empty object from the string "{}", false from the string "false", and so on. No JSON string that Jansson
 * decodes by default can start with a NUL, as it rejects "\u0000", so a NUL prefix can't be mistaken for a string's
 * first character. A NUL at the start of the value, rather than at the end, is also less likely to be mistaken for the
 * NUL that ends a C string. ydb_encode_s() writes each back as the JSON value it stands for, except $char(0)_"{}" and
 * $char(0)_"[]" at a node that has nodes under it, where neither is a value. There, $char(0)_"{}" says to write the
 * node as an object even if its subscripts are exactly 0 through n - 1. ydb_decode_s() stores $char(0)_"[]" only at a
 * node with nothing under it, but M code can add nodes under an empty array, as under an empty object, so
 * ydb_encode_s() writes a node with $char(0)_"[]" and nodes under it as it writes one without a value: as an array if
 * its subscripts are exactly 0 through n - 1, and as an object if not.
 *
 * A JSON number that M numbers can't hold is also stored after a NUL prefix: an integer with more than 18 significant
 * digits as its digits, e.g. $char(0)_"1234567890123456789", a negative zero as $char(0)_"-0.0", and a real outside the
 * range of M numbers in its shortest "%G" form, e.g. $char(0)_"1.5E+50". None is a canonical number, so ydb_encode_s()
 * can tell them from a JSON string that is one and write them back as JSON numbers.
 *
 *	type is JSON_OBJECT, JSON_ARRAY, JSON_TRUE, JSON_FALSE, or JSON_NULL
 */
STATICFNDEF inline int yed_decode_constant(const ydb_buffer_t *varname, int subs_used, ydb_buffer_t *subsarray, json_type type)
{
	ydb_buffer_t	value_buffer;

	switch (type)
	{
		case JSON_OBJECT:
			value_buffer.len_alloc = SIZEOF(YED_JSON_OBJECT);
			value_buffer.len_used = STR_LIT_LEN(YED_JSON_OBJECT);
			value_buffer.buf_addr = YED_JSON_OBJECT;
			break;
		case JSON_ARRAY:
			value_buffer.len_alloc = SIZEOF(YED_JSON_ARRAY);
			value_buffer.len_used = STR_LIT_LEN(YED_JSON_ARRAY);
			value_buffer.buf_addr = YED_JSON_ARRAY;
			break;
		case JSON_TRUE:
			value_buffer.len_alloc = SIZEOF(YED_JSON_TRUE);
			value_buffer.len_used = STR_LIT_LEN(YED_JSON_TRUE);
			value_buffer.buf_addr = YED_JSON_TRUE;
			break;
		case JSON_FALSE:
			value_buffer.len_alloc = SIZEOF(YED_JSON_FALSE);
			value_buffer.len_used = STR_LIT_LEN(YED_JSON_FALSE);
			value_buffer.buf_addr = YED_JSON_FALSE;
			break;
		default:
			assert(JSON_NULL == type);
			value_buffer.len_alloc = SIZEOF(YED_JSON_NULL);
			value_buffer.len_used = STR_LIT_LEN(YED_JSON_NULL);
			value_buffer.buf_addr = YED_JSON_NULL;
			break;
	}
	return yed_set(varname, subs_used, subsarray, &value_buffer);
}

/*
 * This function code is from json_decref() in jansson.h. We can't call it directly, because it is a static inline
 * function defined in jansson.h, and it calls the json_delete() symbol, which is a regular visible symbol defined
 * in the library. Since we only load the Jansson library when ydb_encode_s() or ydb_decode_s() are invoked, it is
 * loaded at run-time, using the dlsym(3) API. Thus it requires use of function pointers to call through to the
 * symbols that are lazily loaded. The json_delete() function is pointed to by the yed_object_delete() pointer, so
 * when json_decref() calls json_delete(), it is undefined, and we cannot redefine symbols. So instead we duplicate
 * the code from json_decref() in jansson.h here as yed_object_decref(), which hasn't changed in a long time.
 */
void yed_object_decref(json_t *json)
{
	if (json && json->refcount != (size_t)-1 && JSON_INTERNAL_DECREF(json) == 0)
		yed_object_delete(json);
	return;
}

/* Load the Jansson library */
void yed_dl_load(char *ydb_caller_fn)
{
	void	*handle;
	char	*err_str, err_msg[YDB_MAX_ERRORMSG];

	handle = dlopen("libjansson.so", RTLD_LAZY);
	if (NULL == handle)
	{
		COPY_DLLERR_MSG(err_str, err_msg);
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_JANSSONDLERROR, 4, LEN_AND_STR(err_msg), LEN_AND_STR(ydb_caller_fn));
	}
	dlopen_handle_array_add(handle);
	dlerror();	/* Clear any errors that may have been hanging around */
	/* Get the function pointers from the library */
#	define	YDB_ENCODE_DECODE_FNPTR(YED_FNPTR, SYMBOL_NAME)							\
	{													\
		YED_FNPTR = dlsym(handle, SYMBOL_NAME);								\
		if (NULL == YED_FNPTR)										\
		{												\
			COPY_DLLERR_MSG(err_str, err_msg);							\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6)						\
				ERR_JANSSONDLERROR, 4, LEN_AND_STR(err_msg), LEN_AND_STR(ydb_caller_fn));	\
		}												\
	}
#	include "ydb_encode_decode_fnptr_table.h"
	/* The locale for yed_strtod() and yed_shortest_real(), so that a program using the SimpleAPI that sets
	 * LC_NUMERIC to a locale with a decimal comma doesn't change how numbers are read or written. If it can't be
	 * created, they use the program's locale.
	 */
	yed_c_locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
	assert((locale_t)0 != yed_c_locale);
	yed_dl_complete = TRUE;
}
