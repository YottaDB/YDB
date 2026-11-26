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
GBLREF	boolean_t	yed_lydb_rtn;
GBLREF	boolean_t	yed_dl_complete;

/* Jansson function pointers defined in ydb_decode_s.c that ydb_encode_s.c also uses */
GBLREF	json_t	*(*yed_new_object)(void),
		*(*yed_new_array)(void),
		*(*yed_new_string)(const char *, size_t),
		*(*yed_new_integer)(long long),
		*(*yed_new_real)(double),
		*(*yed_new_true)(void),
		*(*yed_new_false)(void),
		*(*yed_new_null)(void);
GBLREF	char	*(*yed_encode_json)(const json_t *, size_t);
GBLREF	int	(*yed_set_object)(json_t *, const char *, json_t *),
		(*yed_set_array)(json_t *, json_t *);

#endif /* YDB_ENCODE_DECODE_INCLUDED */
