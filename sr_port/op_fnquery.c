/****************************************************************
 *								*
 * Copyright (c) 2001-2023 Fidelity National Information	*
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

#include "gtm_string.h"

#include "lv_val.h"
#include "subscript.h"
#include "stringpool.h"
#include "mv_stent.h"
#include "collseq.h"
#include "compiler.h"
#include "op.h"
#include "do_xform.h"
#include "mvalconv.h"
#include "numcmp.h"
#include "promodemo.h"	/* for "demote" prototype used in LV_NODE_GET_KEY */
#include "libyottadb_int.h"

GBLREF bool		undef_inhibit;
GBLREF mv_stent		*mv_chain;
GBLREF spdesc		stringpool;
GBLREF symval		*curr_symval;
GBLREF unsigned char	*msp, *stackwarn, *stacktop;
GBLREF boolean_t	yed_encode_running;

LITREF	mval		literal_null;

/* Similar to IS_IN_STRINGPOOL macro in stringpool.h but we only need to check the start address and can assume the
 * remainder of the string is in the stringpool (saves some arithmetic)
 */
#define	IS_ADDR_IN_STRINGPOOL(PTR) ((((unsigned char *)PTR) < stringpool.top) && ((unsigned char *)PTR >= stringpool.base))

error_def(ERR_LVNULLSUBS);
error_def(ERR_MAXSTRLEN);
error_def(ERR_STACKCRIT);
error_def(ERR_STACKOFLOW);

/* Entry point to return the next subscripted node from a given point in a global variable tree.
 *
 * Parameters:
 *  sbscnt - count of parms
 *  dst    - (1) If call is from generated code, put the formatted reference string here.
 *           (2) If call is from simpleAPI, this address should be NULL as the return of the subscripts is
 *               through an array of mvals located at TREF(sapi_query_node_subs). The reason for using a global
 *		 instead of overloading this parameter is garbage collection needs to also be able to get ahold
 *		 of these values since most of them live in the stringpool.
 *
 * Note - this module runs in two modes:
 *   1. Normal calls from generated code on behalf of a $QUERY() usage.
 *   2. Calls to ydb_node_next_s() from the SimpleAPI.
 * The IS_SIMPLEAPI_MODE macro can determine which mode we are in. The mode regulates how this routine returns its
 * output to the caller. The simpleAPI "returns" its information into a static array allocated at need with the addr
 * cached in TREF(sapi_query_node_subs) with the count of valid entries in TREF(sapi_query_node_subs_cnt) while a
 * YDB runtime call returns a string in the dst mval.
 */
void op_fnquery(int sbscnt, mval *dst, ...)
{
	va_list		var;

	VAR_START(var, dst);
	op_fnquery_va(sbscnt, dst, var);
}

void op_fnquery_va(int sbscnt, mval *dst, va_list var)
{
	boolean_t		found, is_num, is_simpleapi_mode, is_sqlnull, is_str, last_sub_null, nullsubs_implies_firstsub,
				push_v1;
	ht_ent_mname		*tabent;
	int			i, j, nexti, length, dstlen;
	lv_val			*lvn, *v, *ve;
	lvTree			*lvt;
	lvTreeNode		**h1, **h2, *history[MAX_LVSUBSCRIPTS + 1], *node, *nullsubsnode, *nullsubsparent, *parent;
	mname_entry		lvent;
	mval			*arg1 = NULL, **argpp, *argp2, **argpp2, *args[MAX_LVSUBSCRIPTS], *lfrsbs, *mv, tmpmv, tmp_sbs,
				*last_fnquery_ret, *varname, *v1, *v2;
	mval			xform_args[MAX_LVSUBSCRIPTS];	/* for lclcol */
	mstr			format_out, *retsub;
	int			v2_mvtype;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	push_v1 = FALSE;		/* v1 mv_stent assumed not used (v2 always is unless short-return) */
	TREF(sapi_query_node_subs_cnt) = 0;
	assert(3 <= sbscnt);
	sbscnt -= 3;
	varname = va_arg(var, mval *);
	v = va_arg(var, lv_val *);
	assert(v);
	if (varname->str.len > MAX_MIDENT_LEN)
		varname->str.len = MAX_MIDENT_LEN;
	lvent.var_name.len = varname->str.len;
	lvent.var_name.addr = varname->str.addr;
	COMPUTE_HASH_MNAME(&lvent);
	if ((tabent = lookup_hashtab_mname(&curr_symval->h_symtab, &lvent)))
	{	/* if the variable exists find out if it has children */
		ve = (lv_val *)tabent->value;
		assert(ve);
		assert(HTENT_VALID_MNAME(tabent, lv_val, ve));
		assert(LV_IS_BASE_VAR(ve));
		lvt = LV_GET_CHILD(ve);
		assert((NULL == lvt) || (LV_GET_CHILD(v) == lvt));
	} else
		lvt = NULL;
	/* The M runtime command, ZYENCODE, runs in an executable frame, but it calls in to the SimpleAPI to do its work.
	 * So when it calls this function, it needs to execute like it's in SimpleAPI mode, but the IS_SIMPLEAPI_MODE macro
	 * returns false because the top stack frame isn't a call-in frame, as mentioned. yed_encode_running is TRUE while
	 * yed_encode_json() runs, when no M code runs, unlike the rest of ZYENCODE, which fires any trigger on the global
	 * that it stores the JSON string in.
	 */
	is_simpleapi_mode = IS_SIMPLEAPI_MODE || yed_encode_running;
	if (NULL == lvt)
	{
		if (!is_simpleapi_mode)
		{	/* no such unsubscripted variable or no descendants */
			*dst = literal_null;
		}
		return;
	}
	h1 = history;
	*h1++ = (lvTreeNode *)v;
	DEBUG_ONLY(node = NULL);
	for (i = 0, argpp = &args[0]; i < sbscnt; i = nexti, argpp++, h1++)
	{
		arg1 = *argpp = va_arg(var, mval *);
		MV_FORCE_DEFINED(arg1);
		is_str = MV_IS_STRING(arg1);
		nexti = i + 1;
		if (is_str)
		{
			is_sqlnull = MV_IS_SQLNULL(arg1);
			if (!is_sqlnull && (0 == arg1->str.len) && (nexti != sbscnt) && (LVNULLSUBS_NEVER == TREF(lv_null_subs)))
			{	/* This is not the last subscript, we don't allow nulls subs and it was null */
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_LVNULLSUBS);
			}
			if ((is_num = MV_IS_CANONICAL(arg1)))
				MV_FORCE_NUM(arg1);
			/* If the last subscript is a null subscript, strip it below, but only with GT.M null collation. With
			 * GT.M null collation, a null subscript collates after numeric and before string subscripts, so
			 * stripping it lets $QUERY(x(...,"")) return the first node at that level. With standard null
			 * collation, a null subscript collates before every other subscript, so the last subscript is instead
			 * looked up like any other subscript, which returns the node that follows x(...,""), never x(...,"")
			 * itself. ydb_encode_s() (yed_encode_running is TRUE) walks a tree from node to node, so it needs the node
			 * that follows x(...,""), and the last subscript is looked up like any other subscript then too.
			 */
			else if ((nexti == sbscnt) && !is_sqlnull && (0 == arg1->str.len) && !TREF(local_collseq_stdnull)
					&& !yed_encode_running)
			{	/* The last search argument is a null string. For this situation, there is the possibility
				 * of a syntax collision if (1) the user had (for example) specified $Q(a(1,3,"") to get
				 * the first a(1,3,x) node or (2) this is the "next" element that was legitimately returned
				 * by $Query on the last call. If the element a(1,3,"") actually exists, the code whereby
				 * we simply strip off the last null search argument and continue will just find this
				 * element again. Because of this we save the mvals of the subscrips of the last $QUERY
				 * result if the result had a null last subscript. In that case, we will compare the input
				 * variable and subscripts with the last returned value. If they are identical, we will
				 * bypass the elimination of the trailing null subscript. This will allow the successor
				 * element to be found. Note that this is a single value that is kept for the entire
				 * process. Any intervening $QUery calls for other local variables will reset the check.
				 * SE 2/2004 (D9D08-002352).
				 */
				nullsubs_implies_firstsub = TRUE;
				last_fnquery_ret = &TREF(last_fnquery_return_varname);
				if (last_fnquery_ret->str.len && (sbscnt == TREF(last_fnquery_return_subcnt))
				    && (last_fnquery_ret->str.len == varname->str.len)
				    && (0 == memcmp(last_fnquery_ret->str.addr, varname->str.addr, varname->str.len)))
				{	/* We have an equivalent varname and same number subscripts */
					for (j = 0, argpp2 = &args[0], lfrsbs = TADR(last_fnquery_return_sub);
					     j < i; j++, argpp2++, lfrsbs++)
					{	/* For each subscript prior to the trailing null subscript */
						argp2 = *argpp2;
						if (MV_IS_NUMERIC(argp2) && MV_IS_NUMERIC(lfrsbs))
						{	/* Have numeric subscripts */
							if (0 != numcmp(argp2, lfrsbs))
								break;	/* This subscript isn't the same */
						} else if (MV_IS_STRING(argp2) && MV_IS_STRING(lfrsbs))
						{	/* Should be string only in order to compare */
							if (((argp2)->str.len != lfrsbs->str.len)
							    || (0 != memcmp((argp2)->str.addr, lfrsbs->str.addr,
									    lfrsbs->str.len)))
								break;	/* This subscript isn't the same */
						} else
							break;		/* This subscript isn't even close.. */
					}
					if (j == i)
						nullsubs_implies_firstsub = FALSE;	/* Made it through the loop unscathed!! */
				}
				if (nullsubs_implies_firstsub)
				{
					i = nexti;
					assert(i == sbscnt);
					break;
				}
			}
		} else /* Not string */
		{
			assert(MV_IS_NUMERIC(arg1));
			assert(MV_IS_CANONICAL(arg1));
			is_num = TRUE;
		}
		if (!is_num)
		{
			assert(!TREE_KEY_SUBSCR_IS_CANONICAL(arg1->mvtype));
			/* Do not do collation transformations in case of $ZYSQLNULL */
			if (TREF(local_collseq) && !is_sqlnull)
			{
				ALLOC_XFORM_BUFF(arg1->str.len);
				/* D9607-258 changed xback to xform and added xform_args[] to hold mval pointing to
				 * xform'd subscript which is in pool space.  tmp_sbs (which is really a mval) was being
				 * overwritten if >1 alpha subscripts */
				assert(NULL != TREF(lcl_coll_xform_buff));
				tmp_sbs.mvtype = MV_STR;
				tmp_sbs.str.addr = TREF(lcl_coll_xform_buff);
				tmp_sbs.str.len = TREF(max_lcl_coll_xform_bufsiz);
				/* KMK subscript index is i+1 */
				do_xform(TREF(local_collseq), XFORM, &arg1->str, &tmp_sbs.str, &length);
				tmp_sbs.str.len = length;
				s2pool(&(tmp_sbs.str));
				xform_args[i] = tmp_sbs;
				arg1 = &xform_args[i];
			}
			node = lvAvlTreeLookupStr(lvt, arg1, &parent);
		} else
		{
			assert(!MV_IS_SQLNULL(arg1));
			tmp_sbs = *arg1;
			arg1 = &tmp_sbs;
			MV_FORCE_NUM(arg1);
			TREE_KEY_SUBSCR_SET_MV_CANONICAL_BIT(arg1);	/* Used by the lvAvlTreeLookup* functions below */
			if (MVTYPE_IS_INT(arg1->mvtype))
				node = lvAvlTreeLookupInt(lvt, arg1, &parent);
			else
				node = lvAvlTreeLookupNum(lvt, arg1, &parent);
		}
		if (NULL == node)
			break; /* Key not found in tree at this level. find right sibling in "lvt" tree with key="arg1" */
		lvt = LV_GET_CHILD(node);
		*h1 = node;
		if (NULL == lvt)
		{	/* Subtree does not exist at this level. To get $query of input node,
			 * need to start from right sibling of parent level.  */
			assert(h1 >= &history[1]);
			node = *(h1 - 1);
			lvt = LV_GET_CHILD(node);
			assert(NULL != lvt);
			break;
		}
	}
	va_end(var);
	assert(NULL != lvt);
	if (i == sbscnt)
	{
		found = TRUE;
		nullsubsnode = TREF(local_collseq_stdnull)
			?  lvAvlTreeLookupStr(lvt, (treeKeySubscr *)&literal_null, &nullsubsparent)
			: NULL;
		node = (NULL == nullsubsnode) ? lvAvlTreeFirst(lvt) : nullsubsnode;
		assert(NULL != node);
		*h1 = node;
	} else
	{	/* Need to find right sibling. "lvt" is tree to search in and "arg1" is key to search for. */
		assert(NULL != arg1);
		node = lvAvlTreeKeyCollatedNext(lvt, arg1);
		if (NULL != node)
		{
			*h1 = node;
			found = TRUE;
		} else	/* if "node" is still NULL, need to start searching for right siblings at the parent level. */
		{
			found = FALSE;
			h1--;
		}
	}
	/* Saved last query result is irrelevant now */
	TREF(last_fnquery_return_subcnt) = 0;
	(TREF(last_fnquery_return_varname)).mvtype = MV_STR;
	(TREF(last_fnquery_return_varname)).str.len = 0;
	/* The for loop is needed to handle the case where there are undefined lv nodes dangling around with no children.
	 * While such nodes should not be in the tree in the steady state, they can be present for a short duration like
	 * in the command "for c(1)=$query(c)" when we set up the undefined lv node "c(1)" for the FOR loop control variable
	 * and then use "$query(c)" to then initialize "c(1)" with a value. It is possible for an arbitrary number of such
	 * dangling nodes to be present in the tree (e.g. nested "for" loops similar to the above with different subscripted
	 * for loop control variables) but in practice we expect such nodes to be non-existent.
	 */
	for ( ; ; )
	{
		if (!found)
		{
			for ( ; ; --h1)
			{
				assert(h1 >= &history[0]);
				if (h1 == &history[0])
				{
					if (!is_simpleapi_mode)
					{	/* Array size of zero is the signal there is nothing else */
						*dst = literal_null;
					}
					return;
				}
				node = *h1;
				assert(NULL != node);
				/* Find the right sibling (next) subscript */
				node = lvAvlTreeNodeCollatedNext(node);
				if (NULL != node)
				{
					*h1 = node;
					found = TRUE;
					break;
				}
			}
		}
		assert(found);
		/* Go down leftmost subtree path (potentially > 1 avl trees) starting from "node" until you find the first DEFINED mval */
		while (!LV_IS_VAL_DEFINED(node))
		{
			lvt = LV_GET_CHILD(node);
			if (NULL == lvt)
			{
				/* Case of undefined lv node with no children dangling around. Redo outer "for" loop. */
				found = FALSE;
				break;
			}
			nullsubsnode = TREF(local_collseq_stdnull)
				? lvAvlTreeLookupStr(lvt, (treeKeySubscr *)&literal_null, &nullsubsparent)
				: NULL;
			node = (NULL == nullsubsnode) ? lvAvlTreeFirst(lvt) : nullsubsnode;
			assert(NULL != node);
			*++h1 = node;
		}
		if (found)
			break;
	}
	/* Before we start formatting for output, decide whether we will be saving mvals of our subscripts
	 * as we format. We only do this if the last subscript is a null. Bypassing it otherwise is a time saver.
	 */
	last_sub_null = LV_NODE_KEY_IS_NULL_SUBS(node);
	/* The actual return of the next node differs significantly depending on whether this is a $QUERY() call from
	 * generated code or a ydb_node_next_s() call from the simpleAPI. Fork that difference here.
	 */
	if (is_simpleapi_mode)
	{	/* SimpleAPI mode - This routine fills in the mstr array located at TREF(sapi_query_node_subs)
		 * (count is kept in TREF(sapi_query_node_subs_cnt)). The caller of this routine will invoke
		 * sapi_return_subscr_nodes() which takes the the mstr subscript array in TREF(sapi_query_node_subs)
		 * created by this routine and stuffs it into the caller's ydb_buffer_t buffers where pre-allocated
		 * memory is anchored. Also, all values are returned as (unquoted) strings eliminating some
		 * display formatting issues. That all said, we do need at least one protected mval so we can
		 * run n2s to convert numeric subscripts to the string values we need to return.
		 */
		assert(NULL == dst);			/* Output is via TREF(sapi_query_node_subs) instead */
		PUSH_MV_STENT(MVST_MVAL);
		v2 = &mv_chain->mv_st_cont.mvs_mval;
		v2->mvtype = 0;	/* Initialize it to 0 to avoid "stp_gcol" from getting confused if it gets invoked before v2 has
				 * been completely setup.
				 */
		if (last_sub_null)
		{
			if (!IS_ADDR_IN_STRINGPOOL(varname->str.addr))
			{	/* Need to move to stringpool for safe-keeping */
				ENSURE_STP_FREE_SPACE(varname->str.len);
				memcpy(stringpool.free, varname->str.addr, varname->str.len);
				(TREF(last_fnquery_return_varname)).str.addr = (char *)stringpool.free;
				stringpool.free += varname->str.len;
			} else
				(TREF(last_fnquery_return_varname)).str.addr = varname->str.addr;
			(TREF(last_fnquery_return_varname)).str.len = varname->str.len;
			(TREF(last_fnquery_return_varname)).mvtype = MV_STR;
		}
		/* Verify global subscript array is available and if not make it so */
		if (NULL == TREF(sapi_query_node_subs))
			/* Allocate mstr array we need */
			TREF(sapi_query_node_subs) = malloc(SIZEOF(mstr) * YDB_MAX_SUBS);
		for (h2 = &history[1], retsub = TREF(sapi_query_node_subs); h2 <= h1; h2++)
		{
			node = *h2;
			assert(!LV_IS_BASE_VAR(node)); /* guarantees to us that "node" is a "lvTreeNode *" and not "lv_val *" */
			mv = &tmpmv;
			LV_NODE_GET_KEY(node, mv); /* Get node key into "mv" depending on the structure type of "node" */
			if (MV_IS_NUMERIC(mv))
			{	/* Number */
				ENSURE_STP_FREE_SPACE(MAX_NUM_SIZE);
				*v2 = *mv;
				/* Now that we have ensured enough space in the stringpool, we dont expect any more
				 * garbage collections or expansions until we are done with the n2s.
				 */
				DBG_MARK_STRINGPOOL_UNEXPANDABLE;
				n2s(v2);
				/* Now that we are done with any stringpool.free usages, mark as free for expansion */
				DBG_MARK_STRINGPOOL_EXPANDABLE;
				if (last_sub_null)
					TAREF1(last_fnquery_return_sub,(TREF(last_fnquery_return_subcnt))++) = *v2;
			} else
			{	/* String */
				assert(MV_IS_STRING(mv));
				v2->mvtype = 0;	/* Initialize it to 0 to avoid "stp_gcol" from getting confused
						 * if it gets invoked before v2 has been completely setup.
						 */
				is_sqlnull = MV_IS_SQLNULL(mv);
				/* Do not do collation transformations in case of $ZYSQLNULL */
				if (TREF(local_collseq) && !is_sqlnull)
				{
					ALLOC_XFORM_BUFF(mv->str.len);
					assert(NULL != TREF(lcl_coll_xform_buff));
					tmp_sbs.str.addr = TREF(lcl_coll_xform_buff);
					tmp_sbs.str.len = TREF(max_lcl_coll_xform_bufsiz);
					do_xform(TREF(local_collseq), XBACK, &mv->str, &tmp_sbs.str, &length);
					tmp_sbs.str.len = length;
					v2->str = tmp_sbs.str;
				} else
					v2->str = mv->str;
				/* At this point, v2 has been setup to contain the subscript value to return. Make sure
				 * it lives in the stringpool so it is protected and survives the trip back to our
				 * caller.
				 */
				v2->mvtype = (!is_sqlnull ? MV_STR : (MV_STR | MV_SQLNULL));
								/* Now has an active value we need for a bit yet */
				if (!IS_ADDR_IN_STRINGPOOL(v2->str.addr))
					s2pool(&v2->str);
				/* Save subscripts to identify a loop in case last subscript value is actually NULL */
				if (last_sub_null)
				{
					TAREF1(last_fnquery_return_sub,(TREF(last_fnquery_return_subcnt))).mvtype = v2->mvtype;
					TAREF1(last_fnquery_return_sub,(TREF(last_fnquery_return_subcnt))).str.addr = v2->str.addr;
					TAREF1(last_fnquery_return_sub,(TREF(last_fnquery_return_subcnt))++).str.len = v2->str.len;
				}
			}
			/* Save a copy of the mstr in our global subscript structure we'll return to our caller */
			*retsub++ = v2->str;
			(TREF(sapi_query_node_subs_cnt))++;
		}
	} else
	{	/* Call from M code runtime - Format the output string for return to M code */
		assert(NULL != dst);
		ENSURE_STP_FREE_SPACE(varname->str.len + 1);
		PUSH_MV_STENT(MVST_MVAL);
		v1 = &mv_chain->mv_st_cont.mvs_mval;
		v1->mvtype = MV_STR;
		v1->str.len = 0;
		v1->str.addr = (char *)stringpool.free;
		push_v1 = TRUE;
		PUSH_MV_STENT(MVST_MVAL);
		v2 = &mv_chain->mv_st_cont.mvs_mval;
		v2->mvtype = 0;	/* Initialize it to 0 to avoid "stp_gcol" from getting confused if it gets invoked before v2 has
				 * been completely setup.
				 */
		memcpy(stringpool.free, varname->str.addr, varname->str.len);
		if (last_sub_null)
		{
			(TREF(last_fnquery_return_varname)).str.addr = (char *)stringpool.free;
			(TREF(last_fnquery_return_varname)).str.len = varname->str.len;
			(TREF(last_fnquery_return_varname)).mvtype = MV_STR;
		}
		stringpool.free += varname->str.len;
		*stringpool.free++ = '(';
		for (h2 = &history[1]; h2 <= h1; h2++)
		{
			node = *h2;
			assert(!LV_IS_BASE_VAR(node));  /* Guarantees to us that "node" is a "lvTreeNode *" and not "lv_val *" */
			mv = &tmpmv;
			LV_NODE_GET_KEY(node, mv);	/* Get node key into "mv" depending on the structure type of "node" */
			if (MV_IS_NUMERIC(mv))
			{	/* Number */
				if (!IS_STP_SPACE_AVAILABLE(MAX_NUM_SIZE))
				{
					v1->str.len = INTCAST((char *)stringpool.free - v1->str.addr);
					INVOKE_STP_GCOL(MAX_NUM_SIZE);
					if (!IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len))
					{	/* Need to move it to the top */
						ENSURE_IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len, MAX_NUM_SIZE);
						stringpool.free += v1->str.len;
					}
				}
				*v2 = *mv;
				/* Now that we have ensured enough space in the stringpool, we dont expect any more
				 * garbage collections or expansions until we are done with the n2s.
				 */
				DBG_MARK_STRINGPOOL_UNEXPANDABLE;
				n2s(v2);
				/* Now that we are done with any stringpool.free usages, mark as free for expansion */
				DBG_MARK_STRINGPOOL_EXPANDABLE;
				if (last_sub_null)
					TAREF1(last_fnquery_return_sub,(TREF(last_fnquery_return_subcnt))++) = *v2;
			} else
			{	/* String */
				assert(MV_IS_STRING(mv));
				v1->str.len = INTCAST((char *)stringpool.free - v1->str.addr);
				v2->mvtype = 0;	/* Initialize it to 0 to avoid "stp_gcol" from getting confused
						 * if it gets invoked before v2 has been completely setup.
						 */
				is_sqlnull = MV_IS_SQLNULL(mv);
				/* Do not do collation transformations in case of $ZYSQLNULL */
				if (TREF(local_collseq) && !is_sqlnull)
				{
					ALLOC_XFORM_BUFF(mv->str.len);
					assert(NULL != TREF(lcl_coll_xform_buff));
					tmp_sbs.str.addr = TREF(lcl_coll_xform_buff);
					tmp_sbs.str.len = TREF(max_lcl_coll_xform_bufsiz);
					do_xform(TREF(local_collseq), XBACK, &mv->str, &tmp_sbs.str, &length);
					tmp_sbs.str.len = length;
					v2->str = tmp_sbs.str;
				} else
					v2->str = mv->str;
				/* Now that v2->str has been initialized, initialize mvtype as well (doing this in the other
				 * order could cause "stp_gcol" (if invoked in between) to get confused since v2->str is
				 * not yet initialized with current subscript (in the M-stack).
				 */
				v2_mvtype = (!is_sqlnull ? MV_STR : (MV_STR | MV_SQLNULL));
				v2->mvtype = v2_mvtype;
				if (last_sub_null)
				{	/* The last subscript of the result is "", so save each subscript of the result, as the
					 * next call compares the saved subscripts with its input subscripts. Save the subscript
					 * itself, not its formatted form in the $QUERY() result. Copy the subscript to the
					 * stringpool if it is not there, and keep v1 at the end of the stringpool. An empty
					 * subscript needs no copy, as memcmp() of 0 bytes reads nothing and stp_gcol() skips
					 * empty strings.
					 */
					if (v2->str.len && !IS_ADDR_IN_STRINGPOOL(v2->str.addr))
					{
						ENSURE_STP_FREE_SPACE(v2->str.len + v1->str.len);
						memcpy(stringpool.free, v2->str.addr, v2->str.len);
						v2->str.addr = (char *)stringpool.free;
						stringpool.free += v2->str.len;
						memcpy(stringpool.free, v1->str.addr, v1->str.len);
						v1->str.addr = (char *)stringpool.free;
						stringpool.free += v1->str.len;
					}
					TAREF1(last_fnquery_return_sub,(TREF(last_fnquery_return_subcnt))++) = *v2;
				}
				mval_lex(v2, &format_out);
				if (format_out.addr != (char *)stringpool.free)	/* BYPASSOK */
				{	/* We must put the string on the string pool ourself - mval_lex didn't do it
					 * because v2 is a canonical numeric string. It is canonical but has too many
					 * digits to be treated as a number. It must be output as a quoted string. */
					if (!IS_STP_SPACE_AVAILABLE(v2->str.len + 2))
					{
						v1->str.len = INTCAST((char *)stringpool.free - v1->str.addr);
						INVOKE_STP_GCOL(v2->str.len + 2);
						if (!IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len))
						{	/* Need to move it to the top */
							ENSURE_IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len, v2->str.len + 2);
							stringpool.free += v1->str.len;
						}
					}
					*stringpool.free++ = '\"';
					memcpy(stringpool.free, v2->str.addr, v2->str.len);
					stringpool.free += v2->str.len;
					*stringpool.free++ = '\"';
				} else
				{
					if (!IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len))
					{	/* "mval_lex()" invoked "stp_gcol()" and "v1" is no longer at the end.
						 * Need to move "v1" back to the end/top of the stringpool.
						 */
						v2->str = format_out;
						stringpool.free += format_out.len;
						ENSURE_IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len, format_out.len);
						stringpool.free += v1->str.len;
						assert(v2->str.len == format_out.len);
						memcpy(stringpool.free, v2->str.addr, format_out.len);
					}
					stringpool.free += format_out.len;
				}
			}
			if (!IS_STP_SPACE_AVAILABLE(1))
			{
				v1->str.len = INTCAST((char *)stringpool.free - v1->str.addr);
				INVOKE_STP_GCOL(1);
				if (!IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len))
				{	/* Need to move it to the top */
					ENSURE_IS_AT_END_OF_STRINGPOOL(v1->str.addr, v1->str.len, 1);
					stringpool.free += v1->str.len;
				}
			}
			*stringpool.free++ = (h2 < h1 ? ',' : ')');
		}
		dstlen = INTCAST((char *)stringpool.free - v1->str.addr);
		if (MAX_STRLEN < dstlen)
		{	/* Result of $query would be greater than maximum string length allowed. Error out but cleanup before
			 * driving the error.
			 */
			stringpool.free = (unsigned char *)v1->str.addr; /* Remove incomplete $query result from stringpool */
			if (last_sub_null)
			{	/* If TREF(last_fnquery_return_subcnt) was being maintained above, reset it too */
				TREF(last_fnquery_return_subcnt) = 0;
				(TREF(last_fnquery_return_varname)).mvtype = MV_STR;
				(TREF(last_fnquery_return_varname)).str.len = 0;
			}
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_MAXSTRLEN);
		}
		dst->mvtype = MV_STR;
		dst->str.len = dstlen;
		dst->str.addr = v1->str.addr;
	}
	POP_MV_STENT();		/* v2 - this one was always allocated */
	if (push_v1)
	{
		POP_MV_STENT();	/* v1 - this one only allocated in the M runtime path (not simpleAPI path) */
	}
}
