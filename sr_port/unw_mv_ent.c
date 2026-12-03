/****************************************************************
 *								*
 * Copyright (c) 2001-2026 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include "gtm_string.h"
#include "gtm_unistd.h"

#include "lv_val.h"
#include "rtnhdr.h"
#include "error.h"
#include "mv_stent.h"
#include "find_mvstent.h"	/* for zintcmd_active */
#include "gdsroot.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "filestruct.h"
#include "gdskill.h"
#include "jnl.h"
#include "gdscc.h"
#include "buddy_list.h"
#include "tp.h"
#include "gvname_info.h"
#include "op_merge.h"
#include "zwrite.h"
#include "zshow.h"
#include "dpgbldir.h"
#include "dpgbldir_sysops.h"
#include "error_trap.h"		/* for STACK_ZTRAP_EXPLICIT_NULL macro */
#include "op.h"
#include "gt_timer.h"
#include "iosocketdef.h"
#include "have_crit.h"
#include "iormdef.h"
#include "iottdef.h"
#include "stack_frame.h"
#include "alias.h"
#include "tp_timeout.h"
#include "localvarmonitor.h"
#ifdef GTM_TRIGGER
#include "gv_trigger.h"
#include "gtm_trigger.h"
#endif
#include "xfer_enum.h"
#include "deferred_events.h"
#include "deferred_events_queue.h"
#include "ztimeout_routines.h"
#include "try_event_pop.h"

GBLREF symval			*curr_symval;
GBLREF boolean_t		dollar_truth;
GBLREF boolean_t		ztrap_explicit_null;		/* whether $ZTRAP was explicitly set to NULL in this frame */
GBLREF dollar_ecode_type	dollar_ecode;
GBLREF dollar_stack_type	dollar_stack;
GBLREF gd_addr			*gd_header;
GBLREF gv_key			*gv_currkey;
GBLREF gv_namehead		*gv_target;
GBLREF gvzwrite_datablk		*gvzwrite_block;
GBLREF int			merge_args;
GBLREF lv_xnew_var		*xnewvar_anchor;
GBLREF lvzwrite_datablk		*lvzwrite_block;
GBLREF merge_glvn_ptr		mglvnp;
GBLREF mstr			extnam_str;
GBLREF mval			*alias_retarg, dollar_zgbldir;
GBLREF stack_frame		*error_frame, *frame_pointer;
GBLREF unsigned char		*restart_pc, *restart_ctxt;
GBLREF uint4			zwrtacindx;
GBLREF volatile boolean_t	dollar_zininterrupt;
GBLREF volatile int4		outofband;
GBLREF zshow_out		*zwr_output;
GBLREF zwr_hash_table		*zwrhtab;
#ifdef GTM_TRIGGER
GBLREF boolean_t		run_time, *ztvalue_changed_ptr;
GBLREF int			mumps_status;
GBLREF int4			gtm_trigger_depth;
GBLREF mident			*dollar_ztname;
GBLREF mval			*dollar_ztdata, *dollar_ztdelim, *dollar_ztoldval, *dollar_ztriggerop, *dollar_ztupdate;
GBLREF mval			*dollar_ztvalue;
GBLREF symval			*trigr_symval_list;
#  ifdef DEBUG
GBLREF unsigned int		count_prohibit_longjmp;
GBLREF ch_fptr_type		ch_at_trigger_init;
GBLREF gtm_trigger_parms	*gtm_trigprm_last;
GBLREF gv_trigger_t		*gtm_trigdsc_last;		/* For debugging purposes - parms gtm_trigger called with */
#  endif
#endif

#define FREEIFALLOC(ADR) if (NULL != (ADR)) free(ADR)

boolean_t unw_mv_ent(mv_stent *mv_st_ent, boolean_t unwind_newvars)
{
	d_rm_struct		*rm_ptr;
	d_socket_struct		*dsocketptr;
	d_tt_struct		*tt_ptr;
	int4			lcl_outofband;
	var_tabent		lcl_tabent, *tabent_ptr;
	intrpt_state_t		prev_intrpt_state;
	ht_ent_mname		*hte;
	lv_blk			*lp, *lpnext;
	lv_val			*lvval_ptr, *lvlimit;
	lvTree			*lvtree_base, *lvtree_limit;
	lvTreeNode		*node, *node_limit;
	lv_xnew_var		*xnewvar, *xnewvarnext;
	lvzwrite_datablk	*zwrblk, *prevzwrblk;
	socket_interrupt	*sockintr;
	socket_struct		*socketptr;
	zintcmd_ops		zintcmd_command;
	symval			*symval_ptr, *sym;
	zwr_zav_blk		*zavb, *zavb_next;
	unsigned short		zwr_index;
	zwr_sub_lst		*zwr_sub;
	size_t			clrlen;
	DBGRFCT_ONLY(mident_fixed vname;)
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	SET_ACTIVE_LV(NULL, TRUE, actlv_unw_mv_ent);	/* If we get here, subscript set was successful.
							 * Clear active_lv to avoid later cleanup issues */
	switch (mv_st_ent->mv_st_type)
	{
		case MVST_MSAV:
			if (unwind_newvars)
			{
				assert(frame_pointer->type & SFT_COUNT);
				glist_unprotect_str(&mv_st_ent->mv_st_cont.mvs_msav.addr->str);
				mv_st_ent->mv_st_cont.mvs_msav.addr->umval = mv_st_ent->mv_st_cont.mvs_msav.v.umval;
				if (glist_str_protected(&mv_st_ent->mv_st_cont.mvs_msav.v.str))
					glist_transfer_protection_to_from(&mv_st_ent->mv_st_cont.mvs_msav.addr->str,
						&mv_st_ent->mv_st_cont.mvs_msav.v.str);
				if (&(TREF(dollar_etrap)) == mv_st_ent->mv_st_cont.mvs_msav.addr)
				{
					NULLIFY_TRAP(TREF(dollar_ztrap));
					ztrap_explicit_null = FALSE;
				} else if (&(TREF(dollar_ztrap)) == mv_st_ent->mv_st_cont.mvs_msav.addr)
				{
					if (STACK_ZTRAP_EXPLICIT_NULL == (TREF(dollar_ztrap)).str.len)
					{
						NULLIFY_TRAP(TREF(dollar_ztrap));
						ztrap_explicit_null = TRUE;
						if (!dollar_zininterrupt)
						{
							/* exiting error handling & not in interrupt code - check for queued
							 * timed events.
							 */
							TRY_EVENT_POP;
						}
					} else
						ztrap_explicit_null = FALSE;
					NULLIFY_TRAP(TREF(dollar_etrap));
				} else if (mv_st_ent->mv_st_cont.mvs_msav.addr == &dollar_zgbldir)
				{
					assert(glist_mval_in_sync(mv_st_ent->mv_st_cont.mvs_msav.addr));
					/* Restore GLD if a match is found, otherwise defer setting gd_header */
					gd_header = zgbldir_name_lookup_only(&dollar_zgbldir);
					if (gv_currkey)
					{
						gv_currkey->base[0] = 0;
						gv_currkey->prev = gv_currkey->end = 0;
					}
					if (gv_target)
						gv_target->clue.end = 0;
				} else
					assert(glist_mval_in_sync(mv_st_ent->mv_st_cont.mvs_msav.addr));
			} else
				return FALSE;
			return TRUE;
		case MVST_MVAL:
		case MVST_TPHOLD:
		case MVST_STORIG:
			return TRUE;
		case MVST_LVAL:
			/* Reduce the reference count of this unanchored lv_val (current usage as callin argument
			 * holder) and put on free list if no longer in use.
			 */
			lvval_ptr = mv_st_ent->mv_st_cont.mvs_lvval;
			DECR_BASE_REF_NOSYM(lvval_ptr, FALSE);
			return TRUE;
		case MVST_STAB:
			if (unwind_newvars && mv_st_ent->mv_st_cont.mvs_stab)
			{
				assert(mv_st_ent->mv_st_cont.mvs_stab == curr_symval);
				symval_ptr = curr_symval;
				curr_symval = symval_ptr->last_tab;
				(TREF(curr_symval_cycle))++;
				DBGRFCT((stderr, "\n\n***** unw_mv_ent-STAB: ** Symtab pop with 0x"lvaddr" replacing 0x"
					 lvaddr"\n\n", curr_symval, symval_ptr));
#				ifdef GTM_TRIGGER
				/* If this is a trigger symval, don't fully unwind it but rather put it on the trigr_symval_list
				 * so it can be reused without having to be fully recreated again.
				 */
				if (symval_ptr->trigr_symval)
				{	/* Relist it */
					assert(NULL == symval_ptr->xnew_var_list);
					assert(NULL == symval_ptr->xnew_ref_list);
					symval_ptr->last_tab = trigr_symval_list;
					trigr_symval_list = symval_ptr;
					for (lp = symval_ptr->lv_first_block; NULL != lp; lp = lpnext)
					{
						for (lvval_ptr = (lv_val *)LV_BLK_GET_BASE(lp),
							lvlimit = LV_BLK_GET_FREE(lp, lvval_ptr);
								lvval_ptr < lvlimit; lvval_ptr++)
						{
							assert(!glist_str_protected(&lvval_ptr->v.str) || LV_PARENT(lvval_ptr));
							if (NULL == LV_PARENT(lvval_ptr))
								continue;
							glist_unprotect_str(&lvval_ptr->v.str);
						}
						lvval_ptr = (lv_val *)LV_BLK_GET_BASE(lp);
						clrlen = (char *)lvlimit - (char *)lvval_ptr;
						if (clrlen)
						{
							memset(lvval_ptr, 0, clrlen);
							lp->numUsed = 0;
						}
						lpnext = lp->next;
					}
					for (lp = symval_ptr->lvtree_first_block; NULL != lp; lp = lpnext)
					{
						lvtree_base = (lvTree *)LV_BLK_GET_BASE(lp);
						lvtree_limit = LV_BLK_GET_FREE(lp, lvtree_base);
						clrlen = (char *)lvtree_limit - (char *)lvtree_base;
						if (clrlen)
						{
							memset(lvtree_base, 0, clrlen);
							lp->numUsed = 0;
						}
						lpnext = lp->next;
					}
					for (lp = symval_ptr->lvtreenode_first_block; NULL != lp; lp = lpnext)
					{

						for (node = (lvTreeNode *)LV_BLK_GET_BASE(lp),
							node_limit = LV_BLK_GET_FREE(lp, node);
								node < node_limit; node++)
						{
							if (NULL == LV_PARENT(node))
							{
								assert(!glist_str_protected(&node->v.str));
								assert(!glist_lvTreeNode_key_protected(node));
								continue;
							}
							glist_unprotect_str(&node->v.str);
							glist_unprotect_lvTreeNode_key(node);
						}
						node = (lvTreeNode *)LV_BLK_GET_BASE(lp);
						clrlen = (char *)node_limit - (char *)node;
						if (clrlen)
						{
							memset(node, 0, clrlen);
							lp->numUsed = 0;
						}
						lpnext = lp->next;
					}
					reinitialize_hashtab_mname(&symval_ptr->h_symtab);
					/* Note we do not set SFF_UNW_SYMVAL here because this being a trigger related symbol
					 * table, when it unwinds, so has any possible reference to what was using it.
					 */
					return TRUE;
				}
#				endif
				if (symval_ptr->alias_activity && ((NULL != symval_ptr->xnew_var_list) || (NULL != alias_retarg)))
					/* Special cleanup for aliases and passed through vars */
					als_check_xnew_var_aliases(symval_ptr, curr_symval);
				else
				{	/* Drop reference counts & requeue any lv_xnew_var blocks we have */
					assert(NULL == symval_ptr->xnew_ref_list);	/* Without aliases, no ref list possible */
					for (xnewvar = symval_ptr->xnew_var_list; xnewvar; xnewvar = xnewvarnext)
					{
						hte = lookup_hashtab_mname(&curr_symval->h_symtab, &xnewvar->key.umname);
						lvval_ptr = (lv_val *)hte->value;
						assert(lvval_ptr);
						DECR_CREFCNT(lvval_ptr);
						assert(1 <= lvval_ptr->stats.trefcnt);
						DECR_BASE_REF_NOSYM(lvval_ptr, TRUE);
						glist_unprotect_str(&xnewvar->key.var_name);
						xnewvarnext = xnewvar->next;
						xnewvar->next = xnewvar_anchor;
						xnewvar_anchor = xnewvar;
					}
				}
				for (lp = symval_ptr->lv_first_block; NULL != lp; lp = lpnext)
				{
					for (lvval_ptr = (lv_val *)LV_BLK_GET_BASE(lp), lvlimit = LV_BLK_GET_FREE(lp, lvval_ptr);
							lvval_ptr < lvlimit; lvval_ptr++)
					{
						assert(!glist_str_protected(&lvval_ptr->v.str) || LV_PARENT(lvval_ptr));
						if (NULL == LV_PARENT(lvval_ptr))
							continue;
						glist_unprotect_str(&lvval_ptr->v.str);
					}
					lpnext = lp->next;
					free(lp);
				}
				symval_ptr->lv_first_block = NULL;
				for (lp = symval_ptr->lvtree_first_block; NULL != lp; lp = lpnext)
				{
					lpnext = lp->next;
					free(lp);
				}
				symval_ptr->lvtree_first_block = NULL;
				for (lp = symval_ptr->lvtreenode_first_block; NULL != lp; lp = lpnext)
				{
					for (node = (lvTreeNode *)LV_BLK_GET_BASE(lp), node_limit = LV_BLK_GET_FREE(lp, node);
							node < node_limit; node++)
					{
						if (NULL == LV_PARENT(node))
						{
							assert(!glist_str_protected(&node->v.str));
							assert(!glist_lvTreeNode_key_protected(node));
							continue;
						}
						glist_unprotect_str(&node->v.str);
						glist_unprotect_lvTreeNode_key(node);
					}
					lpnext = lp->next;
					free(lp);
				}
				symval_ptr->lvtreenode_first_block = NULL;
				free_hashtab_mname(&symval_ptr->h_symtab);
				free(symval_ptr);
				frame_pointer->flags |= SFF_UNW_SYMVAL;
			} else if (mv_st_ent->mv_st_cont.mvs_stab)
				return FALSE;
			return TRUE;
		case MVST_NTAB:
#			ifdef DEBUG
			tabent_ptr = mv_st_ent->mv_st_cont.mvs_ntab.nam_addr;
			if ((INDIR_MARKED != tabent_ptr->marked) && mv_st_ent->mv_st_cont.mvs_ntab.cur_ltext_addr)
			{
				lcl_tabent = *tabent_ptr;
				tabent_ptr = &lcl_tabent;
				RELOCATE(tabent_ptr->var_name.addr, char *, frame_pointer->rvector->literal_text_adr);
			}
			hte = lookup_hashtab_mname(&curr_symval->h_symtab, tabent_ptr);
#			endif
			assert(hte);
			assert(hte == mv_st_ent->mv_st_cont.mvs_ntab.hte_addr);
			hte = mv_st_ent->mv_st_cont.mvs_ntab.hte_addr;
			lvval_ptr = (lv_val *)hte->value;
			DBGRFCT_ONLY(
				memcpy(vname.c, hte->key.var_name.addr, hte->key.var_name.len);
				vname.c[hte->key.var_name.len] = '\0';
			);
			DBGRFCT((stderr, "unw_mv_ent1: var '%s' hte 0x"lvaddr" being reset from 0x"lvaddr" to 0x"lvaddr"\n",
				 &vname.c, hte, hte->value, mv_st_ent->mv_st_cont.mvs_ntab.save_value));
			hte->value = (char *)mv_st_ent->mv_st_cont.mvs_ntab.save_value;
			if (lvval_ptr)
			{
				DECR_BASE_REF_NOSYM(lvval_ptr, FALSE);
			}
			return TRUE;
		case MVST_PVAL:
			if (mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.hte_addr)
			{
				assert(mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.nam_addr);
#				ifdef DEBUG
				tabent_ptr = mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.nam_addr;
				if (INDIR_MARKED != tabent_ptr->marked && mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.cur_ltext_addr)
				{
					lcl_tabent = *tabent_ptr;
					tabent_ptr = &lcl_tabent;
					RELOCATE(tabent_ptr->var_name.addr, char *,
							mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.cur_ltext_addr);
				}
				hte = lookup_hashtab_mname(&curr_symval->h_symtab, tabent_ptr);
#				endif
				assert(hte);
				assert(hte == mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.hte_addr);
				hte = mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.hte_addr;
				lvval_ptr = (lv_val *)hte->value;	/* lv_val being popped */
				DBGRFCT_ONLY(
					memcpy(vname.c, hte->key.var_name.addr, hte->key.var_name.len);
					vname.c[hte->key.var_name.len] = '\0';
				);
				DBGRFCT((stderr, "unw_mv_ent2: var '%s' hte 0x"lvaddr" being reset from 0x"lvaddr" to 0x"lvaddr"\n",
					 &vname.c, hte, hte->value, mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.save_value));
				hte->value = (char *)mv_st_ent->mv_st_cont.mvs_pval.mvs_ptab.save_value;
				/* At this point lvval_ptr has one of two values:
				 * 1 - It has the same value as in mv_st_ent->mv_st_cont.mvs_pval.mvs_val which is the lv_val
				 *     allocated for use for the duration of this mv_stent (replaced the lv_val saved in
				 *     our save_value field which was restored just above). This is the normal case when
				 *     either this var is not aliased or if it was the source of the alias.
				 * 2 - Say this was variable "A" and someone did a "SET *A=B". In that case, the hashtable entry
				 *     would be pointed to "B" and this temporary lv_val would be already returned to the free
				 *     queue and we no longer need to worry about it. In this case lvval would not be the
				 *     same address as the temp mval yet the same operations need to be done on it. Note that
				 *     an lvval_ptr value of NULL is just a special version of this case since the hashtable
				 *     value would not have changed except for alias processing that freed the original lv_val.
				 * So we end up with two possible types of addrs but we handle them exactly the same - namely
				 * decrement their reference counts and if they have gone to zero meaning nothing else points to
				 * them, then delete them and requeue them.
				 * There really isn't an assert we can put here to validate these conditions since in either case
				 * our var could have become an alias and been "unaliased" many times over.
				 */
				if (lvval_ptr)
					DECR_BASE_REF_NOSYM(lvval_ptr, FALSE);
				return TRUE;
			}
			/* We could use the LV_FREESLOT macro here but we already know which symbol-table we need to use and
			 * hence avoid that step by directly invoking the LV_FLIST_ENQUEUE macro instead. We however ensure
			 * that the bypass is valid by asserting that the symbol table for the lv is indeed what we think it is.
			 */
			assert(curr_symval == LV_GET_SYMVAL(mv_st_ent->mv_st_cont.mvs_pval.mvs_val));
			LV_FLIST_ENQUEUE(&curr_symval->lv_flist, mv_st_ent->mv_st_cont.mvs_pval.mvs_val);
			return TRUE;
		case MVST_NVAL:
			if (unwind_newvars)
			{
				assert(SFT_COUNT & frame_pointer->type);
				assert(mv_st_ent->mv_st_cont.mvs_nval.mvs_ptab.hte_addr);
#				ifdef DEBUG
				hte = lookup_hashtab_mname(&curr_symval->h_symtab, &mv_st_ent->mv_st_cont.mvs_nval.name.umname);
#				endif
				assert(hte);
				assert(hte == mv_st_ent->mv_st_cont.mvs_nval.mvs_ptab.hte_addr);
				hte = mv_st_ent->mv_st_cont.mvs_nval.mvs_ptab.hte_addr;
				lvval_ptr = (lv_val *)hte->value;	/* lv_val being popped */
				DBGRFCT_ONLY(
						memcpy(vname.c, hte->key.var_name.addr, hte->key.var_name.len);
						vname.c[hte->key.var_name.len] = '\0';
					    );
				DBGRFCT((stderr, "unw_mv_ent3: var '%s' hte 0x"lvaddr" being reset from 0x"lvaddr" to 0x"lvaddr"\n",
						&vname.c, hte, hte->value, mv_st_ent->mv_st_cont.mvs_nval.mvs_ptab.save_value));
				hte->value = (char *)mv_st_ent->mv_st_cont.mvs_nval.mvs_ptab.save_value;
				/* See comment in handling of MVST_PVAL above for content and treatment of lvval_ptr */
				if (lvval_ptr)
				{
					DECR_BASE_REF_NOSYM(lvval_ptr, FALSE);
				}
			} else
				return FALSE;
			return TRUE;
		case MVST_STCK:
		case MVST_STCK_SP:
			assert(mvs_size[MVST_STCK] == mvs_size[MVST_STCK_SP]);
			if (0 < mv_st_ent->mv_st_cont.mvs_stck.mvs_stck_size)
				memcpy(*(mv_st_ent->mv_st_cont.mvs_stck.mvs_stck_addr), (char*)mv_st_ent + mvs_size[MVST_STCK],
				       mv_st_ent->mv_st_cont.mvs_stck.mvs_stck_size);
			else
				*(mv_st_ent->mv_st_cont.mvs_stck.mvs_stck_addr) =
					(unsigned char *)mv_st_ent->mv_st_cont.mvs_stck.mvs_stck_val;
			return TRUE;
		case MVST_TVAL:
			dollar_truth = (boolean_t)mv_st_ent->mv_st_cont.mvs_tval;
			return TRUE;
		case MVST_ZINTDEV:
			/* Since the interrupted device frame is popping off, there is no way that the READ
			 * that was interrupted will be resumed (if it already hasn't been). We don't bother
			 * to check if it is or isn't. We just reset the device.
			 */
			if (NULL == mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr)
				return TRUE;	/* already processed */
			switch(mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->type)
			{
				case tt:
					if (NULL != mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr)
					{	/* This mv_stent has not been processed yet */
						tt_ptr = (d_tt_struct *)(mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->dev_sp);
						mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->mupintr = FALSE;
						tt_ptr->tt_state_save.who_saved = ttwhichinvalid;
						mv_st_ent->mv_st_cont.mvs_zintdev.buffer_valid = FALSE;
						mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr = NULL;
					}
					return TRUE;
				case rm:
					if (NULL != mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr)
					{	/* This mv_stent has not been processed yet */
						rm_ptr = (d_rm_struct *)(mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->dev_sp);
						assert(rm_ptr->is_pipe || rm_ptr->fifo || rm_ptr->follow);
						mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->mupintr = FALSE;
						rm_ptr->pipe_save_state.who_saved = pipewhich_invalid;
						mv_st_ent->mv_st_cont.mvs_zintdev.buffer_valid = FALSE;
						mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr = NULL;
					}
					return TRUE;
				case gtmsocket:
					if (NULL != mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr)
					{	/* This mv_stent has not been processed yet */
						dsocketptr = (d_socket_struct *)(mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->dev_sp);
						sockintr = &dsocketptr->sock_save_state;
						sockintr->end_time_valid = FALSE;
						mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr->mupintr = FALSE;
						if (sockwhich_connect == sockintr->who_saved)
						{	/* clean up socketptr structure */
							socketptr = (socket_struct *)mv_st_ent->mv_st_cont.mvs_zintdev.socketptr;
							if (socket_connect_inprogress == socketptr->state
									&& (FD_INVALID != socketptr->sd))
								close(socketptr->sd);
							if (NULL != socketptr->remote.ai_head)
								freeaddrinfo(socketptr->remote.ai_head);
							if (NULL != socketptr->zff.addr)
								free(socketptr->zff.addr);
							if (NULL != socketptr->buffer)
								free(socketptr->buffer);
							iosocket_delimiter((unsigned char *)NULL, 0, socketptr, TRUE);
							free(socketptr);
						}
						sockintr->who_saved = sockwhich_invalid;
					}
					mv_st_ent->mv_st_cont.mvs_zintdev.buffer_valid = FALSE;
					mv_st_ent->mv_st_cont.mvs_zintdev.io_ptr = NULL;
					return TRUE;
				default:
					assertpro(FALSE);	/* No other device should be here */
			}
			break;
		case MVST_ZINTCMD:
			zintcmd_command = mv_st_ent->mv_st_cont.mvs_zintcmd.command;
			if (NULL == mv_st_ent->mv_st_cont.mvs_zintcmd.restart_pc_check)
			{	/* not active */
				assert(ZINTCMD_NOOP == zintcmd_command);
				return TRUE;
			}
			assert((ZINTCMD_NOOP < zintcmd_command) && (ZINTCMD_LAST > zintcmd_command));
			/* restore previous active interrupted command information */
			TAREF1(zintcmd_active, zintcmd_command).restart_pc_last
				= mv_st_ent->mv_st_cont.mvs_zintcmd.restart_pc_prior;
			TAREF1(zintcmd_active, zintcmd_command).restart_ctxt_last
				= mv_st_ent->mv_st_cont.mvs_zintcmd.restart_ctxt_prior;
			TAREF1(zintcmd_active, zintcmd_command).count--;
			assert(0 <= TAREF1(zintcmd_active, zintcmd_command).count);
			return TRUE;
		case MVST_ZINTR:
			/* Restore environment to pre-$zinterrupt evocation. Note the first few elements of MVST_ZINTR
			 * and MVST_TRIGR are the same, so the processing of those elements is commonized.
			 */
			/* Get rid of old values that may exist */
			if (dollar_ecode.begin)
				free(dollar_ecode.begin);
			if (dollar_ecode.array)
				free(dollar_ecode.array);
			if (dollar_stack.begin)
				free(dollar_stack.begin);
			if (dollar_stack.array)
				free(dollar_stack.array);
			/* Restore the old values from dollar_ecode_ci and dollar_stack_ci */
			DBGEHND((stderr, "unw_mv_ent: Restoring saved error frame 0x"lvaddr" over existing error frame value 0x"
				 lvaddr"\n", mv_st_ent->mv_st_cont.mvs_zintr.error_frame_save, error_frame));
			error_frame = mv_st_ent->mv_st_cont.mvs_zintr.error_frame_save;
			memcpy(&dollar_ecode, &mv_st_ent->mv_st_cont.mvs_zintr.dollar_ecode_save, SIZEOF(dollar_ecode));
			memcpy(&dollar_stack, &mv_st_ent->mv_st_cont.mvs_zintr.dollar_stack_save, SIZEOF(dollar_stack));
			/* ZTIMEOUT shares ZINTERRUPT transcendental frame. Explicitly set event since outofband can change */
			lcl_outofband = (frame_pointer->type & SFT_ZINTR) ? jobinterrupt : ztimeout;
			assert((dollar_zininterrupt ? jobinterrupt : ztimeout) == lcl_outofband);
			assert((jobinterrupt == lcl_outofband) == !(frame_pointer->type & SFT_ZTIMEOUT));
			(void)xfer_reset_if_setter(lcl_outofband);
			TAREF1(save_xfer_root, lcl_outofband).event_state = not_in_play;
			dollar_zininterrupt = FALSE; /* Once reset, SIGUSR1s are not ignored and engage event handling */
			TRY_EVENT_POP;							/* Fall into MVST_TRIGR */
		case MVST_TRIGR:
			dollar_truth = (boolean_t)mv_st_ent->mv_st_cont.mvs_trigr.saved_dollar_truth;
			op_gvrectarg(&mv_st_ent->mv_st_cont.mvs_trigr.savtarg);
			extnam_str.len = mv_st_ent->mv_st_cont.mvs_trigr.savextref.len;
			if (extnam_str.len)
				memcpy(extnam_str.addr, mv_st_ent->mv_st_cont.mvs_trigr.savextref.addr, extnam_str.len);
#			ifdef GTM_TRIGGER
			if (MVST_TRIGR != mv_st_ent->mv_st_type) /* MVST_ZINTR common handling ends here */
				return TRUE;
			ztvalue_changed_ptr = mv_st_ent->mv_st_cont.mvs_trigr.ztvalue_changed_ptr;
			dollar_ztvalue = mv_st_ent->mv_st_cont.mvs_trigr.ztvalue_save;
			dollar_ztname = mv_st_ent->mv_st_cont.mvs_trigr.ztname_save;
			dollar_ztdata = mv_st_ent->mv_st_cont.mvs_trigr.ztdata_save;
			dollar_ztdelim = mv_st_ent->mv_st_cont.mvs_trigr.ztdelim_save;
			dollar_ztoldval = mv_st_ent->mv_st_cont.mvs_trigr.ztoldval_save;
			dollar_ztriggerop = mv_st_ent->mv_st_cont.mvs_trigr.ztriggerop_save;
			dollar_ztupdate = mv_st_ent->mv_st_cont.mvs_trigr.ztupdate_save;
			mumps_status = mv_st_ent->mv_st_cont.mvs_trigr.mumps_status_save;
			run_time = mv_st_ent->mv_st_cont.mvs_trigr.run_time_save;
#			ifdef DEBUG
			gtm_trigdsc_last = (gv_trigger_t *)mv_st_ent->mv_st_cont.mvs_trigr.gtm_trigdsc_last_save;
			gtm_trigprm_last = (gtm_trigger_parms *)mv_st_ent->mv_st_cont.mvs_trigr.gtm_trigprm_last_save;
#			endif
			assert(gtm_trigger_depth >= mv_st_ent->mv_st_cont.mvs_trigr.gtm_trigger_depth_save);
			gtm_trigger_depth = mv_st_ent->mv_st_cont.mvs_trigr.gtm_trigger_depth_save;
			if (0 == gtm_trigger_depth)
			{	/* Only restore error handling environment if returning out of trigger-world */
				glist_unprotect_str(&(TREF(dollar_etrap)).str);
				glist_unprotect_str(&(TREF(dollar_ztrap)).str);
				(TREF(dollar_etrap)).umval = mv_st_ent->mv_st_cont.mvs_trigr.dollar_etrap_save.umval;
				if (glist_str_protected(&mv_st_ent->mv_st_cont.mvs_trigr.dollar_etrap_save.str))
					glist_transfer_protection_to_from(&(TREF(dollar_etrap)).str,
						&mv_st_ent->mv_st_cont.mvs_trigr.dollar_etrap_save.str);
				(TREF(dollar_ztrap)).umval = mv_st_ent->mv_st_cont.mvs_trigr.dollar_ztrap_save.umval;
				if (glist_str_protected(&mv_st_ent->mv_st_cont.mvs_trigr.dollar_ztrap_save.str))
					glist_transfer_protection_to_from(&(TREF(dollar_ztrap)).str,
						&mv_st_ent->mv_st_cont.mvs_trigr.dollar_ztrap_save.str);
				ztrap_explicit_null = mv_st_ent->mv_st_cont.mvs_trigr.ztrap_explicit_null_save;
			}
			DEFER_INTERRUPTS(INTRPT_IN_CONDSTK, prev_intrpt_state);
			CHECKHIGHBOUND(mv_st_ent->mv_st_cont.mvs_trigr.ctxt_save);
			CHECKLOWBOUND(mv_st_ent->mv_st_cont.mvs_trigr.ctxt_save);
			ctxt = mv_st_ent->mv_st_cont.mvs_trigr.ctxt_save;
			/* same assert as in gtm_trigger.c */
			assert(((0 == gtm_trigger_depth)
					&& (((ch_at_trigger_init == ctxt->ch)
						|| ((ch_at_trigger_init == (ctxt - 1)->ch)
							&& ((&gvcst_put_ch == ctxt->ch) || (&gvcst_kill_ch == ctxt->ch)
								|| (&gvcst_spr_kill_ch == ctxt->ch))))))
				|| ((0 < gtm_trigger_depth)
					&& (((&mdb_condition_handler == ctxt->ch)
						|| ((&mdb_condition_handler == (ctxt - 1)->ch)
							&& ((&gvcst_put_ch == ctxt->ch) || (&gvcst_kill_ch == ctxt->ch)
								|| (&gvcst_spr_kill_ch == ctxt->ch)))))));
			active_ch = ctxt;
			ctxt->ch_active = FALSE;
			ENABLE_INTERRUPTS(INTRPT_IN_CONDSTK, prev_intrpt_state);
#			endif	/* GTM_TRIGGER */
			return TRUE;
		case MVST_MRGZWRSV:
			merge_args = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_merge_args;
			zwrtacindx = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_zwrtacindx;
			TREF(in_zwrite) = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_in_zwrite;
			if (NULL != mglvnp)
			{	/* Release this block and sub-blocks */
				FREEIFALLOC(mglvnp->gblp[0]);
				FREEIFALLOC(mglvnp->gblp[1]);
				free(mglvnp);
			}
			mglvnp = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_mglvnp;
			if (NULL != lvzwrite_block)
			{
				for (zwrblk = lvzwrite_block; zwrblk; zwrblk = prevzwrblk)
				{
					glist_unprotect_lvzwrite_block(zwrblk, 0, zwrblk->mv_sub_top);
					prevzwrblk = zwrblk->prev;
					FREEIFALLOC(zwrblk->sub);
					free(zwrblk);
				}
			}
			lvzwrite_block = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_lvzwrite_block;
			if (NULL != gvzwrite_block)
			{
				FREEIFALLOC(gvzwrite_block->sub);
				free(gvzwrite_block);
			}
			gvzwrite_block = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_gvzwrite_block;
			zwr_output = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_zwr_output;
			if (NULL != zwrhtab)
			{
				FREEIFALLOC(zwrhtab->h_zwrtab.base);
				FREEIFALLOC(zwrhtab->h_zwrtab.spare_base);
				for (zavb = zwrhtab->first_zwrzavb; zavb; zavb = zavb_next)
				{
					zavb_next = zavb->next;
					while (zavb->zav_free > zavb->zav_base)
						glist_unprotect_str(&(--zavb->zav_free)->zwr_var);
					free(zavb);
				}
				free(zwrhtab);
			}
			zwrhtab = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_zwrhtab;
#			ifdef DEBUG
			count_prohibit_longjmp = mv_st_ent->mv_st_cont.mvs_mrgzwrsv.save_count_prohibit_longjmp;
#			endif
			return TRUE;
		case MVST_L_SYMTAB:
			if (unwind_newvars && mv_st_ent->mv_st_cont.mvs_l_symtab.l_symtab)
			{
				free(mv_st_ent->mv_st_cont.mvs_l_symtab.l_symtab);
				mv_st_ent->mv_st_cont.mvs_l_symtab.l_symtab = NULL;
				assert(frame_pointer->old_frame_pointer);
				assert(frame_pointer->old_frame_pointer->l_symtab
						== mv_st_ent->mv_st_cont.mvs_l_symtab.old_l_symtab);
				frame_pointer->l_symtab = frame_pointer->old_frame_pointer->l_symtab;
			} else if (mv_st_ent->mv_st_cont.mvs_l_symtab.l_symtab)
				return FALSE;
			break;
		default:
			assertpro(mv_st_ent->mv_st_type != mv_st_ent->mv_st_type);
			break;
	}
	return TRUE;
}
