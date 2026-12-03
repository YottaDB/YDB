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

#include "gdsroot.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "cdb_sc.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "gdskill.h"
#include "gdscc.h"
#include "gdsbml.h"
#include "ccp.h"
#include "error.h"
#include "filestruct.h"
#include "jnl.h"
#include "buddy_list.h"		/* needed for tp.h */
#include "tp.h"
#include "tp_frame.h"
#include "sleep_cnt.h"
#include "t_retry.h"
#include "format_targ_key.h"
#include "send_msg.h"
#include "longset.h"		/* needed for cws_insert.h */
#include "cws_insert.h"
#include "wcs_mm_recover.h"
#include "wcs_sleep.h"
#include "have_crit.h"
#include "gdsbgtr.h"		/* for the BG_TRACE_PRO macros */
#include "wcs_backoff.h"
#include "tp_restart.h"
#include "gtm_ctype.h"		/* for ISALPHA_ASCII */
#include "anticipatory_freeze.h"
#include "wcs_recover.h"
#include "wbox_test_init.h"
#include "getzposition.h"
#include "process_reorg_encrypt_restart.h"
#ifdef GTM_TRIGGER
#include "gtm_trigger_trc.h"
#endif
#include "gvcst_protos.h"
#include "gtmimagename.h"
#include "caller_id.h"
#include "mupip_reorg_encrypt.h"
#ifdef DEBUG
#include "repl_msg.h"
#include "gtmsource.h"
#endif
#include "inline_atomic_pid.h"

/* In mu_reorg if we are in gvcst_bmp_mark_free, we actually have a valid gv_target. Find its root before the next iteration
 * in mu_reorg.
 */
#define WANT_REDO_ROOT_SEARCH								\
			(	(NULL != gv_target)					\
			     && (DIR_ROOT != gv_target->root)				\
			     && !redo_root_search_done					\
			     && !TREF(in_gvcst_redo_root_search)			\
			     && !mu_upgrade_in_prog					\
			     && !mu_reorg_encrypt_in_prog				\
			     && (!TREF(in_gvcst_bmp_mark_free) || mu_reorg_process)	\
			)

GBLREF	boolean_t		caller_id_flag;
GBLREF	sgmnt_addrs		*cs_addrs;
GBLREF	sgmnt_data_ptr_t	cs_data;
GBLREF	short			crash_count;
GBLREF	uint4			dollar_tlevel;
GBLREF	uint4			process_id;
GBLREF	gd_region		*gv_cur_region;
GBLREF	gv_key			*gv_currkey;
GBLREF	gv_namehead		*gv_target;
GBLREF	tp_frame		*tp_pointer;
GBLREF	trans_num		start_tn;
GBLREF	unsigned char		cw_set_depth, cw_map_depth, t_fail_hist[CDB_MAX_TRIES];
GBLREF	cw_set_element		cw_set[];
GBLREF	boolean_t		mu_reorg_process;
GBLREF	uint4			mu_reorg_encrypt_in_prog;
GBLREF	uint4			mu_upgrade_in_prog;
GBLREF	unsigned int		t_tries;
GBLREF	uint4			t_err;
GBLREF	jnl_gbls_t		jgbl;
GBLREF	boolean_t		is_dollar_incr;
GBLREF	uint4			update_trans;
GBLREF	sgmnt_addrs		*reorg_encrypt_restart_csa;

#ifdef GTM_TRIGGER
GBLREF	boolean_t		skip_INVOKE_RESTART;
#endif

#ifdef DEBUG
GBLDEF	unsigned char		t_fail_hist_dbg[T_FAIL_HIST_DBG_SIZE];
GBLDEF	unsigned int		t_tries_dbg;
GBLREF	sgm_info		*sgm_info_ptr;
GBLREF	boolean_t		mupip_jnl_recover;
#endif

GBLREF	boolean_t		is_updproc;
GBLREF	boolean_t		need_kip_incr;
GBLREF	sgmnt_addrs		*kip_csa;
GBLREF	jnlpool_addrs_ptr_t	jnlpool;

error_def(ERR_DBROLLEDBACK);
error_def(ERR_GVFAILCORE);
error_def(ERR_REPLONLNRLBK);
error_def(ERR_GBLOFLOW);
error_def(ERR_GVINCRFAIL);
error_def(ERR_GVIS);
error_def(ERR_GVPUTFAIL);
error_def(ERR_TPRETRY);
error_def(ERR_NONTPRESTART);

#define UNPIN_BMLS_IF_NEEDED												\
MBSTART {														\
	unsigned char depth;												\
															\
	depth = (cw_map_depth) ? cw_map_depth : cw_set_depth;								\
	if (depth)													\
	{														\
		for (cse = &cw_set[depth - 1]; (dba_bg == csa->hdr->acc_meth) && (cw_set <= cse); cse--)		\
		{	/* Release BMLs if blocks added and still owned */						\
			if (gds_t_writemap != cse->mode)								\
				break; /* Done with bitmaps */								\
			assert(IS_BITMAP_BLK(cse->blk));								\
			BML_RSRV_IF_EXP(cse->cr, CR_BLKEMPTY, process_id, 0);						\
		}													\
	}														\
} MBEND

void t_retry(enum cdb_sc failure)
{
	tp_frame		*tf;
	unsigned char		buff[MAX_ZWR_KEY_SZ], *end, fail_hist[RESTART_CODE_EXPANSION_FACTOR];
	short			tl;
	sgmnt_addrs		*csa;
	sgmnt_data_ptr_t	csd;
	node_local_ptr_t	cnl;
#	ifdef DEBUG
	unsigned int		tries;
#	endif
	boolean_t		skip_invoke_restart;
	boolean_t		redo_root_search_done = FALSE;
	unsigned int		c, local_t_tries;
	mstr			gvname_mstr, reg_mstr;
	gd_region		*restart_reg;
	mval			t_restart_entryref;
	jnlpool_addrs_ptr_t	save_jnlpool;
	cw_set_element		*cse;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
#	ifdef GTM_TRIGGER
	skip_invoke_restart = skip_INVOKE_RESTART;	/* note down global value in local variable */
	GTMTRIG_ONLY(DBGTRIGR((stderr, "t_retry: entered\n")));
#	else
	skip_invoke_restart = FALSE;	/* no triggers so set local variable to default state */
#	endif
	/* We expect t_retry to be invoked with an abnormal failure code. mupip reorg is the only exception and can pass
	 * cdb_sc_normal failure code in case it finds a global variable existed at start of reorg, but not when it came
	 * into mu_reorg and did a gvcst_search. It cannot confirm this unless it holds crit for which it has to wait
	 * until the final retry which is why we accept this way of invoking t_retry. MUPIP REORG -UPGRADE also can pass
	 * cdb_sc_normal while repeating the entire directory tree hierarchy. Assert accordingly.
	 */
	assert((cdb_sc_normal != failure) || mu_reorg_process || mu_upgrade_in_prog);
	t_fail_hist[t_tries] = (unsigned char)failure;
	if (mu_reorg_process)
		CWS_RESET;
	DEBUG_ONLY(TREF(donot_commit) = FALSE;)
	csa = cs_addrs;
	cnl = csa ? csa->nl : NULL;	/* making sure we do not try to dereference a NULL pointer */
	save_jnlpool = jnlpool;
	if (!dollar_tlevel)
	{
#		ifdef DEBUG
		if (0 == t_tries)
			t_tries_dbg = 0;
		assert(ARRAYSIZE(t_fail_hist_dbg) > t_tries_dbg);
		t_fail_hist_dbg[t_tries_dbg++] = (unsigned char)failure;
		if (csa && csa->jnlpool)
			jnlpool = csa->jnlpool;
		TRACE_TRANS_RESTART(failure);
#		endif
		if (cdb_sc_instancefreeze == failure)
		{
			assert(REPL_ALLOWED(csa->hdr)); /* otherwise, a cdb_sc_instancefreeze retry would not have been signalled */
			WAIT_FOR_REPL_INST_UNFREEZE(csa);
		}
		/* Even though rollback and recover operate standalone, there are certain kind of restarts that can still happen
		 * either due to whitebox test cases or stomping on our own buffers causing cdb_sc_lostcr/cdb_sc_rmisalign. Assert
		 * accordingly
		 */
		assert(!mupip_jnl_recover || WB_COMMIT_ERR_ENABLED || (CDB_STAGNATE > t_tries));
		SET_WC_BLOCKED_FINAL_RETRY_IF_NEEDED(csa, cnl, failure);	/* set wc_blocked if cache related status */
#		ifdef DEBUG
		if (cnl && (dba_bg == csa->hdr->acc_meth))
			GTM_WHITE_BOX_TEST(WBTEST_FORCE_WCS_GET_SPACE_CACHEVRFY, cnl->wc_blocked, WC_BLOCK_RECOVER); /* or wbox */
#		endif
		TREF(prev_t_tries) = t_tries;
		TREF(rlbk_during_redo_root) = FALSE;
		switch (t_tries)
		{
			case 0:
				INCR_GVSTATS_COUNTER(csa, cnl, n_nontp_retries_0, 1);
				break;
			case 1:
				INCR_GVSTATS_COUNTER(csa, cnl, n_nontp_retries_1, 1);
				break;
			case 2:
				INCR_GVSTATS_COUNTER(csa, cnl, n_nontp_retries_2, 1);
				break;
			default:
				assert(3 == t_tries);
				INCR_GVSTATS_COUNTER(csa, cnl, n_nontp_retries_3, 1);
				break;
		}
		UPDATE_CRASH_COUNT(csa, crash_count);
		if (TREF(nontprestart_log_delta) && (((TREF(nontprestart_count))++ < TREF(nontprestart_log_first)) ||
		    (0 == ((TREF(nontprestart_count) - TREF(nontprestart_log_first)) % TREF(nontprestart_log_delta)))))
		{
			if (csa->dir_tree == gv_target)
			{
				gvname_mstr.addr = (char *)gvname_dirtree;
				gvname_mstr.len = gvname_dirtree_len;
			}
			else if (NULL != gv_target)
			{
				if (NULL == (end = format_targ_key(buff, MAX_ZWR_KEY_SZ, gv_currkey, TRUE)))
					end = &buff[MAX_ZWR_KEY_SZ - 1];
				assert(buff[0] == '^');
				/* ^ is in the error message itself so increase the head pointer by 1 below */
				gvname_mstr.addr = (char*)(buff + 1);
				gvname_mstr.len = end - buff - 1;
			} else if ((cdb_sc_badbitmap == failure) || (cdb_sc_bmlmod == failure))
			{
				assert(IS_BITMAP_BLK(TAREF1(t_fail_hist_blk, t_tries)));
				gvname_mstr.addr = (char *)gvname_bitmap;
				gvname_mstr.len = gvname_bitmap_len;
			} else
			{
				gvname_mstr.addr = (char *)gvname_unknown;
				gvname_mstr.len = gvname_unknown_len;
			}
			assert(gvname_mstr.len != 0);
			restart_reg = gv_cur_region;
			if (NULL != restart_reg)
			{
				assert(IS_STATSDB_REG(restart_reg)	/* global ^%YGS if, and only if, statsDB */
				? !memcmp(&gv_currkey->base, STATSDB_GBLNAME, STATSDB_GBLNAME_LEN)
				: memcmp(&gv_currkey->base, STATSDB_GBLNAME, STATSDB_GBLNAME_LEN));
				reg_mstr.len = restart_reg->dyn.addr->fname_len;
				reg_mstr.addr = (char *)restart_reg->dyn.addr->fname;
			} else
			{
				reg_mstr.len = 0;
				reg_mstr.addr = NULL;
			}
			caller_id_flag = FALSE;				/* don't want caller_id in the operator log */
			if (IS_GTM_IMAGE)
				getzposition(&t_restart_entryref);
			else
			{
				t_restart_entryref.mvtype = MV_STR;
				t_restart_entryref.str.addr = NULL;
				t_restart_entryref.str.len = 0;
			}
			caller_id_flag = TRUE;
			for (c = local_t_tries = 0; local_t_tries <= t_tries; local_t_tries++)
			{	/* in case of non-printable code provide hex representation */
				if (ISALPHA_ASCII(t_fail_hist[local_t_tries]) || ISDIGIT_ASCII(t_fail_hist[local_t_tries])
						|| ISPUNCT_ASCII(t_fail_hist[local_t_tries])) /* currently, only is alpha needed */
					fail_hist[c++] = t_fail_hist[local_t_tries++];
				else
				{
					assert((c + 4) < RESTART_CODE_EXPANSION_FACTOR);
					memcpy(&fail_hist[c++], "0x", STR_LIT_LEN("0x"));
					c++;
					i2hex_blkfill(t_fail_hist[local_t_tries++], &fail_hist[c++], 1);
					if (local_t_tries < t_tries)
						fail_hist[c++] = ';';
				}
			}
			assert((cdb_sc_blkmod != t_fail_hist[t_tries]) || (0 != TAREF1(t_fail_hist_blk, t_tries)));
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(15) ERR_NONTPRESTART, 13, RTS_ERROR_MSTR(&reg_mstr), c, &fail_hist,
				&(TAREF1(t_fail_hist_blk, t_tries)), RTS_ERROR_MSTR(&gvname_mstr),
				((cdb_sc_blkmod == failure) ? TREF(blkmod_fail_level) : 0),
				((cdb_sc_blkmod == failure) ? TREF(blkmod_fail_type) : tp_blkmod_nomod),
				RTS_ERROR_MSTR(&t_restart_entryref.str), RTS_ERROR_MSTR(&(TREF(logtag_value))));
		}
		/* If the restart code is something that should not increment t_tries, handle that by decrementing t_tries
		 * for these special codes just before incrementing it unconditionally. Note that this should be done ONLY IF
		 * t_tries is CDB_STAGNATE or higher and not for lower values as otherwise it can cause livelocks (e.g.
		 * because cnl->wc_blocked is set to TRUE, it is possible we end up restarting with cdb_sc_helpedout
		 * without even doing a cache-recovery (due to the fast path in t_end that does not invoke grab_crit in case
		 * of read-only transactions). In this case, not incrementing t_tries causes us to eternally retry
		 * the transaction with no one eventually grabbing crit and doing the cache-recovery).
		 */
		assert(CDB_STAGNATE >= t_tries);
		if (CDB_STAGNATE <= t_tries)
		{
			assert(cdb_sc_bkupss_statemod != failure); /* backup and snapshot state change cannot happen in
								    * final retry as they need crit which is held by us */
			/* The following type of restarts can happen in the final retry.
			 * (a) cdb_sc_jnlstatemod : This is expected because csa->jnl_state is noted from csd->jnl_state only
			 *     if they are different INSIDE crit. Therefore it is possible that in the final retry one might start
			 *     with a stale value of csa->jnl_state which is noticed only in t_end just before commit as a
			 *     result of which we would restart. Such a restart is okay (instead of the checking for jnl state
			 *     change during the beginning of final retry) since jnl state changes are considered infrequent that
			 *     too in the final retry.
			 * (b) cdb_sc_jnlclose : journaling might get turned off in the final retry INSIDE crit while trying to
			 *     flush journal buffer or during extending the journal file (due to possible disk issues) in which
			 *     case we come here with t_tries = CDB_STAGNATE.
			 * (c) cdb_sc_helpedout : cnl->wc_blocked being TRUE as well as file extension in MM (both of which is
			 *     caused due to another process) can happen in final retry with failure status set to cdb_sc_helpedout
			 * (d) cdb_sc_needcrit : See GTM-7004 for how this is possible and why only a max of one such restart
			 *     per non-TP transaction is possible.
			 * (e) cdb_sc_onln_rlbk[1,2] : See comment below as to why we allow online rollback related restarts even
			 *     in the final retry.
			 * (f) cdb_sc_instancefreeze : Instance freeze detected while crit held.
			 * (g) cdb_sc_gvtrootmod2 : Similar to (e), but can be caused by MUPIP TRUNCATE as well
			 * (h) cdb_sc_reorg_encrypt : Concurrent update of encryption settings due to MUPIP REORG -ENCRYPT.
			 * (i) cdb_sc_gvtrootnonzero : It is possible that a GVT gets created just before we get crit in the
			 *	final retry inside "gvcst_put2". In that case a cdb_sc_gvtrootnonzero restart is possible while in
			 *	the final retry.
			 * (j) cdb_sc_phase2waitfail : We notice a block with a non-zero cr->in_tend in "t_qread" for the first
			 *	time in the final retry.
			 */
			assert(cdb_sc_optrestart != failure);
			assert(cdb_sc_wcs_recover != failure);	/* This restart code is possible in final retry only in TP */
			if (is_final_retry_code(failure))
			{
				/* t_tries should never be greater than t_tries_dbg. The only exception is if this is DSE or online
				 * rollback operates with t_tries = CDB_STAGNATE and restarts if wc_blocked is set outside crit.
				 * But that's possible only if white box test cases to induce Phase 1 and Phase 2 errors are set.
				 * So, assert accordingly.
				 */
				assert((t_tries <= t_tries_dbg) || (csa->hold_onto_crit && WB_COMMIT_ERR_ENABLED));
				/* Assert that the same kind of restart code can never occur more than once once we go to the
				 * final retry. The exceptions are:
				 * - cdb_sc_helpedout happens due to other procs setting cnl->wc_blocked to TRUE w/o holding crit
				 * - cdb_sc_onln_rlbk2 occurs across many regs in a trigger transaction or second phase of a kill
				 */
				assert(failure == t_fail_hist_dbg[t_tries_dbg - 1]);
				DEBUG_ONLY(
					for (tries = CDB_STAGNATE; tries < t_tries_dbg - 1; tries++)
						assert((t_fail_hist_dbg[tries] != failure)	|| (cdb_sc_helpedout == failure)
												|| (cdb_sc_onln_rlbk2 == failure));
				)
				t_tries = CDB_STAGNATE - 1;
			}
		}
		/* If failure code is "cdb_sc_reorg_encrypt", handle it before we get crit. Just like it is done in "tp_restart".
		 * Note: It would be more consistent if we move the entire "switch (failure)" block of code below to happen
		 * before we get crit (just like is done in "tp_restart") but not sure if there are any correctness issues there.
		 */
		if (failure == cdb_sc_reorg_encrypt)
		{	/* Even though the failure code is "cdb_sc_reorg_encrypt", it is possible
			 * "process_reorg_encrypt_restart" was already called from "t_qread" which then
			 * returned "cdb_sc_reorg_encrypt" that ended up in tp_restart. "reorg_encrypt_restart_csa" would
			 * have been reset to NULL after opening the new keys in that case so no need to call it again.
			 */
			if (NULL != reorg_encrypt_restart_csa)
			{
				assert(csa == reorg_encrypt_restart_csa);
				if (!csa->now_crit)
				{
					process_reorg_encrypt_restart();
					assert(NULL == reorg_encrypt_restart_csa);
				} else
				{	/* We are holding crit and need to do "process_reorg_encrypt_restart" (possible
					 * if we noticed the "cdb_sc_reorg_encrypt" restart in the 2nd retry in "t_end".
					 * In this case, we need to release crit to avoid heavyweight encryption handle
					 * open operations inside crit. And need to reobtain crit afterwards. The
					 * existing function "grab_crit_encr_cycle_sync" does exactly that.
					 */
					rel_crit(gv_cur_region);
					process_reorg_encrypt_restart();
					assert(NULL == reorg_encrypt_restart_csa);
					grab_crit_encr_cycle_sync(gv_cur_region, WS_48);
				}
			}
		}
		assert(NULL == reorg_encrypt_restart_csa);
		if (CDB_STAGNATE <= ++t_tries)
		{
			DEBUG_ONLY(TREF(ok_to_call_wcs_recover) = TRUE;)
			/* Use "grab_crit_encr_cycle_sync" (and not "grab_crit") to grab crit. This way we are guaranteed the
			 * encryption cycles are in sync at the start of the final retry and dont need to restart again while
			 * holding crit because of that (and otherwise invoke heavyweight "process_reorg_encrypt_restart"
			 * while holding crit).
			 */
			if (!csa->hold_onto_crit)
				grab_crit_encr_cycle_sync(gv_cur_region, WS_49);
			else if (WC_BLOCK_RECOVER == cnl->wc_blocked)
			{	/* Possible ONLY for online rollback or DSE that grabs crit during startup and never grabs again.
				 * In such cases grab_crit (such as above) is skipped. As a result wcs_recover is also skipped.
				 * To avoid this, do wcs_recover if wc_blocked is TRUE. But, that's possible only if white box test
				 * cases to induce Phase 1 and Phase 2 errors are set. So, assert accordingly.
				 */
				assert(WB_COMMIT_ERR_ENABLED);
				wcs_recover(gv_cur_region);
				/* Note that if a concurrent Phase 2 error sets wc_blocked to TRUE anytime between now
				 * and the wc_blocked check at the top of t_end, we'll end up restarting and doing wcs_recover
				 * on the next restart.
				 */
			}
			if ((MISMATCH_ROOT_CYCLES(csa, cnl)) && (failure != cdb_sc_gvtrootmod2))
			{	/* Came to handle a restart code !cdb_sc_gvtrootmod2 in the final retry and grab_crit before going
				 * to final retry. As part of grabbing crit, we detected an online rollback. Although we could treat
				 * this as just an online rollback restart and handle it by syncing cycles, but by doing so, we will
				 * loose the information that an online rollback happened when we go back to gvcst_{put,kill}. This
				 * is usually fine except when we are in implicit TP (due to triggers). In case of implicit TP,
				 * gvcst_{put,kill} has specific code to handle online rollback differently than other restart codes
				 * Because of this reason, we don't want to sync cycles but instead continue with the final retry.
				 * t_end/tp_tend/tp_hist will notice the cycle mismatch and will restart (once more) in final retry
				 * with the appropriate cdb_sc code which gvcst_put/gvcst_kill will intercept and act accordingly.
				 * Even if we are not syncing cycles, we need to do other basic cleanup to ensure the final retry
				 * proceeds smoothly.
				 */
				RESET_ALL_GVT_CLUES;
				UNPIN_BMLS_IF_NEEDED;
				cw_set_depth = 0;
				cw_map_depth = 0;
				if (WANT_REDO_ROOT_SEARCH)
				{
					gvcst_redo_root_search();
					redo_root_search_done = TRUE;
				}
			}
			assert(csa->now_crit);
			DEBUG_ONLY(TREF(ok_to_call_wcs_recover) = FALSE;)
			csd = cs_data;
			if (CDB_STAGNATE == t_tries)
			{
				if (FROZEN_HARD(csa) && update_trans)
				{	/* Final retry on an update transaction and region is frozen.
					 * Wait for it to be unfrozen and only then grab crit.
					 */
					GRAB_UNFROZEN_CRIT(gv_cur_region, csa, WS_50);
				}
			} else
			{
				assert((failure != cdb_sc_helpedout) && (failure != cdb_sc_jnlclose)
					&& (failure != cdb_sc_jnlstatemod) && (failure != cdb_sc_bkupss_statemod)
					&& (failure != cdb_sc_inhibitkills));
				local_t_tries = t_tries;
				if (!csa->hold_onto_crit)
				{
					rel_crit(gv_cur_region);
					t_tries = 0;
				}
				if (NULL == (end = format_targ_key(buff, MAX_ZWR_KEY_SZ, gv_currkey, TRUE)))
					end = &buff[MAX_ZWR_KEY_SZ - 1];
				if (cdb_sc_gbloflow == failure)
				{
					gv_currkey->end = 0;
					send_msg_csa(CSA_ARG(csa) VARLSTCNT(4) ERR_GBLOFLOW, 2, DB_LEN_STR(csa->region));
					RTS_ERROR_CSA_ABT(csa, VARLSTCNT(4) ERR_GBLOFLOW, 2, DB_LEN_STR(csa->region));
				}
				if (IS_DOLLAR_INCREMENT)
				{
					assert(ERR_GVPUTFAIL == t_err);
					t_err = ERR_GVINCRFAIL;	/* print more specific error message */
				}
				send_msg_csa(CSA_ARG(csa) VARLSTCNT(9) t_err, 2, local_t_tries, t_fail_hist,
						   ERR_GVIS, 2, end-buff, buff, ERR_GVFAILCORE);
#				ifdef DEBUG
				/* Core is not needed. We intentionally create this error. */
				if (!gtm_white_box_test_case_enabled)
#				endif
				gtm_fork_n_core();
				rts_error_csa(CSA_ARG(csa) VARLSTCNT(8) t_err, 2, local_t_tries, t_fail_hist, ERR_GVIS, 2, end-buff,
						buff);
			}
		}
		CHECK_MM_DBFILEXT_REMAP_IF_NEEDED(csa, gv_cur_region);
		if ((cdb_sc_blockflush == failure) && !CCP_SEGMENT_STATE(cnl, CCST_MASK_HAVE_DIRTY_BUFFERS))
		{
			assert(csa->hdr->clustered);
			CCP_FID_MSG(gv_cur_region, CCTR_FLUSHLK);
			ccp_userwait(gv_cur_region, CCST_MASK_HAVE_DIRTY_BUFFERS, 0, 0);
		}
		UNPIN_BMLS_IF_NEEDED;
		cw_set_depth = 0;
		cw_map_depth = 0;
		/* In case triggers are supported, make sure we start with latest copy of file header's db_trigger_cycle
		 * to avoid unnecessary cdb_sc_triggermod type of restarts.
		 */
		GTMTRIG_ONLY(csa->db_trigger_cycle = csa->hdr->db_trigger_cycle);
		GTMTRIG_ONLY(DBGTRIGR((stderr, "t_retry: csa->db_trigger_cycle updated to %d\n", csa->db_trigger_cycle)));
		start_tn = csa->ti->curr_tn;
		/* Note: If gv_target was NULL before the start of a transaction and the only operations done inside the transaction
		 * are trigger deletions causing bitmap free operations which got restarted due to a concurrent update, we can
		 * reach here with gv_target being NULL.
		 */
		if (NULL != gv_target)
			gv_target->clue.end = 0;
		switch (failure)
		{
			case cdb_sc_onln_rlbk1:
			case cdb_sc_onln_rlbk2:
				/* restarted due to online rollback */
				if (!redo_root_search_done)
					RESET_ALL_GVT_CLUES;
				if (!TREF(in_gvcst_bmp_mark_free) || mu_reorg_process)
				{	/* Handle cleanup beyond just resetting clues */
					if (cdb_sc_onln_rlbk2 == failure)
					{
						if (IS_MCODE_RUNNING || TREF(issue_DBROLLEDBACK_anyways))
						{	/* We are in Non-TP and an online rollback took the database to a prior
							 * state. If we are in M code OR the caller has asked us to issue the
							 * DBROLLEDBACK rts_error unconditionally (MUPIP LOAD for eg.), then issue
							 * the DBROLLEDBACK. If this is M code we also increment $ZONLNRLBK ISV and
							 * do other necessary cleanup before issuing the rts_error. Instead of
							 * checking for M code, do the cleanup anyways
							 */
							assert(!is_updproc);
							(TREF(dollar_zonlnrlbk))++;
							/* Since "only_reset_clues_if_onln_rlbk" is FALSE, we are NOT in the
							 * second phase of KILL. So, assert that kip_csa is still NULL.
							 */
							assert(NULL == kip_csa);
							RTS_ERROR_CSA_ABT(csa, VARLSTCNT(1) ERR_DBROLLEDBACK);
						}
					}
					assert(!redo_root_search_done);
					if (WANT_REDO_ROOT_SEARCH)
						gvcst_redo_root_search();
					if (is_updproc)
						RTS_ERROR_CSA_ABT(csa, VARLSTCNT(1) ERR_REPLONLNRLBK);
				}
#				ifdef DEBUG
				else
				{	/* Detected ONLINE ROLLBACK during second phase of KILLs in which case we don't want to do
					 * increment $ZONLNRLBK or SYNC cycles. Instead we will stop the second phase of the KILLs
					 * and return to the caller to continue with the next transaction at which point we will
					 * detect ONLINE ROLLBACK again and take the appropriate action.
					 * Note: as long as we are in Non-TP, kip_csa will be NULL in second phase of KILL. Only
					 * exception is if we started out as TP and did KILLs and after the commit, invoked
					 * gvcst_bmp_mark_free to complete the second phase of the KILL. So, assert accordingly.
					 */
					assert((NULL != kip_csa) || ((NULL != sgm_info_ptr) && (NULL != sgm_info_ptr->kip_csa)));
					/* Note: DECR_KIP done by gvcst_kill (in case of Non-TP) or op_tcommit (in case of TP) takes
					 * care of resetting kip_csa and decrementing cs_data->kill_in_prog. So, we don't need to do
					 * it here explicitly.
					 */
				}
#				endif
				break;
			case cdb_sc_gvtrootmod:		/* failure signaled by gvcst_kill */
			case cdb_sc_gvtrootnonzero:	/* failure signaled by gvcst_put */
				/* If "gvcst_redo_root_search" has not yet been invoked in t_retry, do that now */
				assert(NULL != gv_target);
				if (!redo_root_search_done && (NULL != gv_target) && (DIR_ROOT != gv_target->root))
					gvcst_redo_root_search();
				break;
			case cdb_sc_gvtrootmod2:
				if (!redo_root_search_done)
					RESET_ALL_GVT_CLUES;
				/* It is possible for a read-only transaction to release crit after detecting gvtrootmod2, during
				 * which time yet another root block could have moved. In that case, the MISMATCH_ROOT_CYCLES check
				 * would have already done the redo_root_search.
				 */
				assert(!redo_root_search_done || !update_trans);
				if (WANT_REDO_ROOT_SEARCH)
				{	/* Note: An online rollback can occur DURING gvcst_redo_root_search, which can remove gbls
					 * from db, leading to gv_target->root being 0, even though failure code is not
					 * cdb_sc_onln_rlbk2
					 */
					gvcst_redo_root_search();
				}
				break;
			case cdb_sc_phase2waitfail:
				/* No action needed since if we are in the final retry, we would have set wc_blocked (as part of
				 * the SET_WC_BLOCKED_FINAL_RETRY_IF_NEEDED call above) and the "grab_crit_encr_cycle_sync" call
				 * done a few lines later would have called "grab_crit" & "wcs_recover" which would have
				 * fixed the phase2-commit/non-zero-"cr->in_tend" issue.
				 */
				break;
			default:
				break;
		}
		assert(NULL == reorg_encrypt_restart_csa);
	} else
	{	/* for TP, do the minimum; most of the logic is in tp_restart, because it is also invoked directly from t_commit */
		assert(failure == t_fail_hist[t_tries]);
		assert((NULL == csa) || (NULL != csa->hdr));	/* both csa and csa->hdr should be NULL or non-NULL. */
		if (NULL != csa)
		{
			SET_WC_BLOCKED_FINAL_RETRY_IF_NEEDED(csa, cnl, failure);
			TP_RETRY_ACCOUNTING(csa, cnl);
		} else /* csa can be NULL if cur_reg is not open yet (cdb_sc_needcrit) */
			assert(((CDB_STAGNATE == t_tries) && (cdb_sc_needcrit == failure))
					/* csa null when retying a call from ZPrint/$text */
					|| ((cdb_sc_triggermod == failure) && (WBTEST_ENABLED(WBTEST_HELPOUT_TRIGDEFBAD))));
		if (NULL != gv_target)
		{
			if (cdb_sc_blkmod != failure)
				TP_TRACE_HIST(CR_BLKEMPTY, gv_target);
			gv_target->clue.end = 0;
		} else /* gv_target is NULL; allow t_retry done from gvcst_init or ZPrint/$text trigger code */
			assert(((CDB_STAGNATE <= t_tries) && ((cdb_sc_needcrit == failure) || have_crit(CRIT_HAVE_ANY_REG)))
					|| ((cdb_sc_triggermod == failure) && (WBTEST_ENABLED(WBTEST_HELPOUT_TRIGDEFBAD))));
		if (!skip_invoke_restart)
		{
			GTMTRIG_ONLY(DBGTRIGR((stderr, "t_retry: invoking restart logic (INVOKE_RESTART)\n")));
			INVOKE_RESTART;
		} else	/* explicit trigger update caused implicit tp wrap so should return to caller without rts_error */
		{
			GTMTRIG_ONLY(DBGTRIGR((stderr, "t_retry: invoking tp_restart directly\n")));
			tp_restart(1, !TP_RESTART_HANDLES_ERRORS);
		}
	}
}
