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

#ifndef YDB_ENCODE_DECODE_INCLUDED
#define YDB_ENCODE_DECODE_INCLUDED

#include <jansson.h>

/*
 * YED_NUL is a convenience for the ASCII NUL byte, which is used to end C strings and to encode JSON strings that would
 * otherwise be coerced into canonical numbers.
 *
 * The YED_JSON_TRUE, YED_JSON_FALSE, and YED_JSON_NULL constants represent the JSON value types: true, false, and null.
 * They have a NUL prefix (a byte that isn't allowed in JSON that Jansson decodes by default) to disambiguate them from
 * their string counterparts when stored in M arrays.
 *
 * The YED_JSON_OBJECT and YED_JSON_ARRAY constants are stored as the value of an M node for a JSON object or array that
 * the M array can't otherwise show: an empty one, which has no nodes under it, or an object whose keys are exactly 0
 * through n - 1, which yed_array_test() would take for an array. They also have a NUL prefix, so they can't be confused
 * with the strings "{}" and "[]".
 *
 * A JSON number that M numbers can't hold is also stored after a NUL prefix: an integer with more than YED_M_DIGITS
 * significant digits as its digits, e.g. $char(0)_"1234567890123456789", a negative zero as YED_JSON_NEGATIVE_ZERO, and
 * a real outside the range of M numbers (at least 1E-43 and less than 1E47) in its shortest "%G" form, e.g.
 * $char(0)_"1.5E+50". YED_M_EXP_MIN and YED_M_EXP_MAX are the lowest and highest exponents of that range in "%G" form.
 * None of these is a canonical number, so they can't be confused with a JSON string that is a canonical number after a
 * NUL prefix.
 *
 * A JSON real is an IEEE 754 double. YED_PRECISION (15) is the most significant digits a decimal number can have and
 * always convert to a double and back unchanged. YED_MAX_PRECISION (17) is the fewest that always tell one double from
 * all others. yed_shortest_real() writes a double with the fewest significant digits that convert back to it, at most
 * YED_MAX_PRECISION, so that 0.1 is written as 0.1, not as 0.10000000000000001, while 42.689803664099244 keeps all of
 * its digits. M numbers hold YED_M_DIGITS (18) significant digits, so the digits of every double fit.
 * Numbers are read and written in the C locale, since M and JSON always use a decimal point, whatever LC_NUMERIC a
 * program using the SimpleAPI has set.
 *
 * The buffers that hold the string form of a long long or a double are MAX_NUM_SIZE, the space n2s() reserves for the
 * string form of an M number, since they may be converted in place to a canonical M number. That is more than either
 * needs with its NUL prefix: 21 characters for a long long and 25 for a double.
 *
 * See note at yed_decode_constant() in ydb_decode_s.c for more details.
 */
#define YED_NUL			'\0'
#define YED_JSON_OBJECT		"\0{}"
#define YED_JSON_ARRAY		"\0[]"
#define YED_JSON_TRUE		"\0true"
#define YED_JSON_FALSE		"\0false"
#define YED_JSON_NULL		"\0null"
#define YED_JSON_NEGATIVE_ZERO	"\0-0.0"
#define YED_PRECISION		15
#define YED_MAX_PRECISION	17
#define YED_M_DIGITS		18
#define YED_M_EXP_MIN		-43
#define YED_M_EXP_MAX		46

/* Functions defined in ydb_decode_s.c that ydb_encode_s.c also uses */
int	yed_shortest_real(double value, char *buffer, int size, boolean_t upper);
double	yed_strtod(const char *str);
void	yed_dl_load(char *ydb_caller_fn);
void	yed_object_decref(json_t *json);

/* Functions defined in ydb_encode_s.c that ydb_decode_s.c also uses */
boolean_t	yed_is_canonical(ydb_buffer_t buff);
boolean_t	yed_is_integer(ydb_buffer_t buff, long long *value);

/* Defined in gbldefs.c */
GBLREF	boolean_t		yed_encode_running;	/* TRUE while yed_encode_json() runs (for op_gvquery() and op_fnquery()) */
GBLREF	boolean_t		yed_m_command;		/* TRUE while an M command runs yed_decode_json() or yed_encode_json() */
GBLREF	libyottadb_routines	yed_save_active_rtn;	/* the routine that YED_INIT found active, for an M command */
GBLREF	boolean_t		yed_dl_complete;

/* Makes ROUTINE the active routine again after ydb_decode_s() or ydb_encode_s() makes a SimpleAPI call, since that call ends
 * with LIBYOTTADB_DONE (see ENCODE_DECODE_IS_CALLER)
 */
#define YED_ACTIVE_AGAIN(ROUTINE)								\
MBSTART {											\
	assert(LYDB_RTN_NONE == TREF(libyottadb_active_rtn));					\
	TREF(libyottadb_active_rtn) = ROUTINE;							\
} MBEND

/* YED_INIT starts yed_decode_json() and yed_encode_json(), and YED_DONE ends them, the way their caller needs. When
 * ydb_decode_s() or ydb_encode_s() calls them, M_COMMAND is FALSE, and the macros run LIBYOTTADB_INIT and
 * LIBYOTTADB_DONE, as every SimpleAPI function does at its start and end. Those two functions have already run
 * VERIFY_NON_THREADED_API, the other check that a SimpleAPI function starts with. When op_zydecode() or op_zyencode()
 * calls them for ZYDECODE or ZYENCODE, M_COMMAND is TRUE. M code runs in the YottaDB engine's thread, in its own M
 * frame, so the command needs neither the SIMPLEAPINOTALLOWED check, which keeps an application that uses the
 * SimpleThreadAPI from calling SimpleAPI functions, nor a nested call-in frame. But the command cannot start while a
 * SimpleAPI function is active, as in a trigger that ydb_set_s() fires, so YED_INIT issues SIMPLEAPINEST then, which
 * op_zydecode() and op_zyencode() report as the cause of ZYDECODEINCOMPL or ZYENCODEINCOMPL. M code that ydb_ci_t() or
 * ydb_cip_t() runs has LYDB_RTN_YDB_CI or LYDB_RTN_YDB_CIP active, which the command allows, and YED_DONE makes active
 * again. Each return from yed_decode_json() and yed_encode_json() after YED_INIT must run YED_DONE first. YED_INIT keeps
 * that routine in yed_save_active_rtn, as yed_done_after_zgoto() also makes it active again when a ZGOTO skips YED_DONE.
 */
#define YED_INIT(ROUTINE, M_COMMAND)												\
MBSTART {															\
	if (M_COMMAND)														\
	{															\
		yed_save_active_rtn = TREF(libyottadb_active_rtn);								\
		if ((LYDB_RTN_NONE != yed_save_active_rtn) && (LYDB_RTN_YDB_CI != yed_save_active_rtn)				\
			&& (LYDB_RTN_YDB_CIP != yed_save_active_rtn))								\
		{														\
			SETUP_GENERIC_ERROR_2PARMS(YDB_ERR_SIMPLEAPINEST, LYDBRTNNAME(yed_save_active_rtn),			\
				LYDBRTNNAME(ROUTINE));										\
			return YDB_ERR_SIMPLEAPINEST;										\
		}														\
		assert(!yed_m_command);												\
		TREF(libyottadb_active_rtn) = ROUTINE;										\
		yed_m_command = TRUE;												\
	} else															\
		LIBYOTTADB_INIT(ROUTINE, (int));										\
} MBEND

#define YED_DONE(M_COMMAND)													\
MBSTART {															\
	if (M_COMMAND)														\
	{															\
		yed_m_command = FALSE;												\
		TREF(libyottadb_active_rtn) = yed_save_active_rtn;								\
	} else															\
		LIBYOTTADB_DONE;												\
} MBEND

/* Jansson function pointers defined in ydb_decode_s.c that ydb_encode_s.c also uses */
GBLREF	json_t	*(*yed_new_object)(void),
		*(*yed_new_array)(void),
		*(*yed_new_string)(const char *, size_t),
		*(*yed_new_integer)(long long),
		*(*yed_new_real)(double),
		*(*yed_new_true)(void),
		*(*yed_new_false)(void),
		*(*yed_new_null)(void);
GBLREF	int	(*yed_dump_json)(const json_t *, json_dump_callback_t, void *, size_t);
GBLREF	int	(*yed_set_object)(json_t *, const char *, json_t *),
		(*yed_set_array)(json_t *, json_t *);

#endif /* YDB_ENCODE_DECODE_INCLUDED */
