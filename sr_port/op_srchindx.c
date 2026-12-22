/****************************************************************
 *								*
 * Copyright (c) 2001-2021 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2020-2026 YottaDB LLC and/or its subsidiaries.	*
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
#include "mvalconv.h"

error_def(ERR_LVNULLSUBS);

#define IS_INTEGER 0

/* Looks up the subscript "key" under the node "lv" (which is not NULL). Returns the node of that subscript, or NULL if
 * that node does not exist. "op_srchindx()" and the functions for a fixed number of subscripts ("op_srchindx1()" etc.)
 * use this function for each subscript. Note that the LVNULLSUBS error below is issued without a "va_end()" in the
 * "op_srchindx()" case. That is okay as "va_end()" does nothing on the supported platforms.
 */
static inline lvTreeNode *op_srchindx_level(lvTreeNode *lv, mval *key) __attribute__ ((always_inline));
static inline lvTreeNode *op_srchindx_level(lvTreeNode *lv, mval *key)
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

lv_val	*op_srchindx(UNIX_ONLY_COMMA(int argcnt) lv_val *lv, ...)
{
	VMS_ONLY(int		argcnt;)
	mval			*key;
	va_list			var;

	VAR_START(var, lv);
	VMS_ONLY(va_count(argcnt);)
	while (lv && (0 < --argcnt))
	{
		key = va_arg(var, mval *);
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key);
	}
	va_end(var);
	return lv;
}

/* The functions below do what "op_srchindx()" does for a reference with 1, 2 and 3 subscripts respectively. The compiler
 * generates a call to one of these (OC_SRCHINDX1 etc.) instead of to "op_srchindx()" for such a reference. These are not
 * variadic functions and have no loop over the subscripts, which makes these faster than "op_srchindx()".
 * "argcnt" is the number of subscripts plus 1 (as in "op_srchindx()") and is not used other than in an assert.
 */
lv_val	*op_srchindx1(int argcnt, lv_val *lv, mval *key1)
{
	assert(2 == argcnt);
	if (NULL != lv)
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key1);
	return lv;
}

lv_val	*op_srchindx2(int argcnt, lv_val *lv, mval *key1, mval *key2)
{
	assert(3 == argcnt);
	if (NULL != lv)
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key1);
	if (NULL != lv)
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key2);
	return lv;
}

lv_val	*op_srchindx3(int argcnt, lv_val *lv, mval *key1, mval *key2, mval *key3)
{
	assert(4 == argcnt);
	if (NULL != lv)
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key1);
	if (NULL != lv)
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key2);
	if (NULL != lv)
		lv = (lv_val *)op_srchindx_level((lvTreeNode *)lv, key3);
	return lv;
}
