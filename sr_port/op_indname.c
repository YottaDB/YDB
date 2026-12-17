/****************************************************************
 *								*
 * Copyright (c) 2001-2022 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include "gtm_string.h"

#include "compiler.h"
#include "stringpool.h"
#include "op.h"
#include "lv_val.h"
#include "indr_fast_lvn.h"

GBLREF spdesc stringpool;

error_def(ERR_INDRMAXLEN);
error_def(ERR_VAREXPECTED);

void op_indname(mval *dst, mval *target, mval *subs)
{
	boolean_t	quoted;
	int		i;
	unsigned char	*cp, *end, *out, *start;

	MV_FORCE_STR(target);
	if (0 == target->str.len)
		stx_error(ERR_VAREXPECTED);
	MV_FORCE_STR(subs);
	if ((target->str.len + subs->str.len) > MAX_SRCLINE)
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_INDRMAXLEN, 1, MAX_SRCLINE);
	ENSURE_STP_FREE_SPACE(target->str.len + subs->str.len + 3);	/* at most 3 more for the "@#(" added below */
	start = out = stringpool.free;
	for (cp = (unsigned char *)target->str.addr, i = target->str.len, quoted = 0; i; i--)
	{	/* simple parsing transfer rather than memcpy so an embedded "comment" doesn't cause premature truncation */
		if ('"' == *cp)
			quoted	= !quoted;
		if ((';' == *cp) && !quoted)
			break;		/* comment delimiter means the value is complete */
		*out++ = *cp++;
	}
	/* "quoted" can still be TRUE here if the target has an unbalanced quote (e.g. a value of a single "). That is user
	 * input and not a bug; compiling the resulting name issues a VAREXPECTED error.
	 */
	if ((*start == '@') && (0 != subs->str.len))
	{
		*out++ = '@';
		*out++ = '#';
		*out++ = '(';
	} else
	{
		end = out - 1;
		/* "end" is before "start" if the target is empty up to the comment delimiter (e.g. a value of ";"). The byte there
		 * belongs to some other string in the stringpool.
		 */
		if ((end >= start) && (*end == ')'))
			*end = ',';	/* replace trailing ')' with a comma since we're appending more subscripts */
		else
			*out++ = '(';
	}
	memcpy(out, subs->str.addr, subs->str.len);
	out += subs->str.len;
	dst->mvtype = MV_STR;
	dst->str.addr = (char *)stringpool.free;
	dst->str.len = INTCAST((char *)out - dst->str.addr);
	stringpool.free = out;
	/* Record this string so that the fast indirection path can give its stringpool space back once a read has
	 * located the node it names (see indr_fast_lvn_release)
	 */
	indr_fast_lvn_record_name(dst);
	return;
}
