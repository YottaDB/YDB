/****************************************************************
 *								*
 * Copyright (c) 2001-2021 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2017-2026 YottaDB LLC and/or its subsidiaries. *
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include <stdarg.h>

#include "lv_val.h"
#include "collseq.h"
#include "stringpool.h"
#include "do_xform.h"
#include "undx.h"
#include "mvalconv.h"
#include "libyottadb_int.h"

#define IS_INTEGER 0

GBLREF bool		undef_inhibit;

LITREF mval		literal_null;

error_def(ERR_LVNULLSUBS);
error_def(ERR_LVUNDEF);

/* Looks up the subscript "key" under the node "lv" (which is not NULL). Returns the node of that subscript, or NULL if
 * that node does not exist. "op_getindx()" and the functions for a fixed number of subscripts ("op_getindx1()" etc.)
 * use this function for each subscript. Note that the LVNULLSUBS error below is issued without a "va_end()" in the
 * "op_getindx()" case. That is okay as "va_end()" does nothing on the supported platforms.
 */
static inline lvTreeNode *op_getindx_level(lvTreeNode *lv, mval *key) __attribute__ ((always_inline));
static inline lvTreeNode *op_getindx_level(lvTreeNode *lv, mval *key)
{
	boolean_t		is_canonical, is_sqlnull;
	int                     length;
	mval			tmp_sbs;
	lvTree			*lvt;
	lvTreeNode		*parent, *fastNode;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	lvt = LV_GET_CHILD(lv);
	if (NULL == lvt)
		return NULL;
	MV_FORCE_DEFINED(key);
	if (LV_FAST_LOOKUP_OK(lvt, key, NULL != TREF(local_collseq)) && lvAvlTreeFastLookup(lvt, key, &fastNode, &parent))
		return fastNode;	/* "fastNode" is NULL if the node does not exist */
	is_canonical = MV_IS_CANONICAL(key);
	if (!is_canonical)
	{
		assert(!TREE_KEY_SUBSCR_IS_CANONICAL(key->mvtype));
		assert(MV_IS_STRING(key));
		is_sqlnull = MV_IS_SQLNULL(key);
		/* If input "key" is $ZYSQLNULL, then do not do NULLSUBS checks or collation transformations */
		if (!is_sqlnull)
		{
			if ((0 == key->str.len) && (LVNULLSUBS_NEVER == TREF(lv_null_subs)))
				RTS_ERROR_ABT(VARLSTCNT(1) ERR_LVNULLSUBS);
			if (TREF(local_collseq))
			{
				ALLOC_XFORM_BUFF(key->str.len);
				tmp_sbs.mvtype = MV_STR;
				tmp_sbs.str.len = TREF(max_lcl_coll_xform_bufsiz);
				assert(NULL != TREF(lcl_coll_xform_buff));
				tmp_sbs.str.addr = TREF(lcl_coll_xform_buff);
				do_xform(TREF(local_collseq), XFORM, &key->str, &tmp_sbs.str, &length);
				tmp_sbs.str.len = length;
				s2pool(&(tmp_sbs.str));
				key = &tmp_sbs;
			}
		}
		return lvAvlTreeLookupStr(lvt, key, &parent);
	}
	/* Need to set canonical bit before calling tree search functions.
	 * But input mval could be read-only so cannot modify that even if temporarily.
	 * So take a copy of the mval and modify that instead.
	 */
	assert(!MV_IS_SQLNULL(key));
	tmp_sbs = *key;
	key = &tmp_sbs;
	MV_FORCE_NUM(key);
	TREE_KEY_SUBSCR_SET_MV_CANONICAL_BIT(key);	/* used by the lvAvlTreeLookup* functions below */
	if (MVTYPE_IS_INT(tmp_sbs.mvtype))
		return lvAvlTreeLookupInt(lvt, key, &parent);
	return lvAvlTreeLookupNum(lvt, key, &parent);
}

/* Handles a node that does not exist or has no value, for the functions for a fixed number of subscripts ("op_getindx1()"
 * etc.). "subs" is the number of subscripts, which follow as "mval *" parameters. Returns what "op_getindx()" returns in
 * this case, or issues an LVUNDEF error. This is a separate function that is not inlined so that the callers, which are
 * not variadic functions, stay small.
 */
STATICFNDCL lv_val *op_getindx_undef(lv_val *start, int subs, ...) __attribute__ ((noinline));
STATICFNDEF lv_val *op_getindx_undef(lv_val *start, int subs, ...)
{
	unsigned char		buff[512], *end;
	va_list			var;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	/* See comment in "op_getindx()" for why LYDB_RTN_GET is checked below */
	if (undef_inhibit || (LYDB_RTN_GET == TREF(libyottadb_active_rtn)))
		return (lv_val *)&literal_null;
	VAR_START(var, subs);
	end = undx(start, var, subs, buff, SIZEOF(buff));
	va_end(var);
	RTS_ERROR_ABT(VARLSTCNT(4) ERR_LVUNDEF, 2, end - buff, buff);
	return NULL;	/* not reached */
}

lv_val	*op_getindx(UNIX_ONLY_COMMA(int argcnt) lv_val *start, ...)
{
	VMS_ONLY(int		argcnt;)
	int			arg1;
	mval			*key;
	lvTreeNode		*lv;
	unsigned char		buff[512], *end;
	va_list			var;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	VAR_START(var, start);
	VMS_ONLY(va_count(argcnt));
	lv = (lvTreeNode *)start;
	arg1 = --argcnt;
	while (lv && (0 < argcnt--))
	{
		key = va_arg(var, mval *);
		lv = op_getindx_level(lv, key);
	}
	va_end(var);
	if (!lv || !LV_IS_VAL_DEFINED(lv))
	{	/* If coming in through "ydb_get_s" (SimpleAPI/SimpleThreadAPI), do not issue LVUNDEF here since
		 * the variable name is most likely not added to the lv hash table which means the LVUNDEF error
		 * would show a lvn with subscripts but without a local variable name. Let caller "ydb_get_s" figure
		 * out how to correctly issue the LVUNDEF error. Hence the check for LYDB_RTN_GET below.
		 */
		if (undef_inhibit || (LYDB_RTN_GET == TREF(libyottadb_active_rtn)))
			lv = (lvTreeNode *)&literal_null;
		else
		{
			VAR_START(var, start);
			end = undx(start, var, arg1, buff, SIZEOF(buff));
			va_end(var);
			RTS_ERROR_ABT(VARLSTCNT(4) ERR_LVUNDEF, 2, end - buff, buff);
		}
	}
	return (lv_val *)lv;
}

/* The functions below do what "op_getindx()" does for a reference with 1, 2 and 3 subscripts respectively. The compiler
 * generates a call to one of these (OC_GETINDX1 etc.) instead of to "op_getindx()" for such a reference. These are not
 * variadic functions and have no loop over the subscripts, which makes these faster than "op_getindx()".
 * "argcnt" is the number of subscripts plus 1 (as in "op_getindx()") and is not used other than in an assert.
 */
lv_val	*op_getindx1(int argcnt, lv_val *start, mval *key1)
{
	lvTreeNode	*lv;

	assert(2 == argcnt);
	lv = (lvTreeNode *)start;
	if (NULL != lv)
		lv = op_getindx_level(lv, key1);
	if ((NULL == lv) || !LV_IS_VAL_DEFINED(lv))
		return op_getindx_undef(start, 1, key1);
	return (lv_val *)lv;
}

lv_val	*op_getindx2(int argcnt, lv_val *start, mval *key1, mval *key2)
{
	lvTreeNode	*lv;

	assert(3 == argcnt);
	lv = (lvTreeNode *)start;
	if (NULL != lv)
		lv = op_getindx_level(lv, key1);
	if (NULL != lv)
		lv = op_getindx_level(lv, key2);
	if ((NULL == lv) || !LV_IS_VAL_DEFINED(lv))
		return op_getindx_undef(start, 2, key1, key2);
	return (lv_val *)lv;
}

lv_val	*op_getindx3(int argcnt, lv_val *start, mval *key1, mval *key2, mval *key3)
{
	lvTreeNode	*lv;

	assert(4 == argcnt);
	lv = (lvTreeNode *)start;
	if (NULL != lv)
		lv = op_getindx_level(lv, key1);
	if (NULL != lv)
		lv = op_getindx_level(lv, key2);
	if (NULL != lv)
		lv = op_getindx_level(lv, key3);
	if ((NULL == lv) || !LV_IS_VAL_DEFINED(lv))
		return op_getindx_undef(start, 3, key1, key2, key3);
	return (lv_val *)lv;
}
