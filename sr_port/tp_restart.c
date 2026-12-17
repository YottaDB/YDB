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

#include "gtm_string.h"

#include "gdsroot.h"
#include "gdsblk.h"
#include "gdskill.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "filestruct.h"
#include "gdscc.h"
#include "cdb_sc.h"
#include "error.h"
#include "iosp.h"		/* for declaration of SS_NORMAL */
#include "jnl.h"
#include "mv_stent.h"
#include "stack_frame.h"
#include "buddy_list.h"		/* needed for tp.h */
#include "tp.h"
#include "tp_frame.h"
#include "gtm_stdio.h"
#include "gtm_stdlib.h"		/* for ATOI */
#include "send_msg.h"
#include "op.h"
#include "io.h"
#include "targ_alloc.h"
#include "getzposition.h"
#include "wcs_recover.h"
#include "tp_unwind.h"
#include "wcs_backoff.h"
#include "rel_quant.h"
#include "wcs_mm_recover.h"
#include "tp_restart.h"
#include "repl_msg.h"		/* for gtmsource.h */
#include "gtmsource.h"		/* for jnlpool_addrs structure definition */
#include "wbox_test_init.h"
#include "gtmimagename.h"
#include "have_crit.h"
#include "anticipatory_freeze.h"
#include "format_targ_key.h"
#include "mupip_reorg_encrypt.h"
#include "process_reorg_encrypt_restart.h"
#ifdef GTM_TRIGGER
#include "gv_trigger.h"
#include "gtm_trigger.h"
#endif
#ifdef DEBUG
#include "caller_id.h"
#endif
#include "gtmci.h"
#include "gvt_inline.h"
#include "lckclr.h"

GBLREF	boolean_t		caller_id_flag, is_updproc, mupip_jnl_recover;
GBLREF	int			dollar_truth, mumps_status;
GBLDEF	int4			n_pvtmods, n_blkmods;
GBLREF	gd_addr			*gd_header;
GBLREF	gv_key			*gv_currkey;
GBLREF	gv_namehead		*gv_target;
GBLREF	gd_region		*gv_cur_region;
GBLREF	jnl_gbls_t		jgbl;
GBLREF	jnlpool_addrs_ptr_t	jnlpool, jnlpool_head;
GBLREF	mstr			extnam_str;
GBLREF	mval			dollar_zgbldir;
GBLREF	mv_stent		*mv_chain;
GBLREF	sgm_info		*sgm_info_ptr;
GBLREF	sgmnt_addrs		*cs_addrs, *cs_addrs_list, *reorg_encrypt_restart_csa;
GBLREF	sgmnt_data		*cs_data;
GBLREF	stack_frame		*frame_pointer;
GBLREF	symval			*curr_symval;
GBLREF	tp_frame		*tp_pointer;
GBLREF	tp_region		*tp_reg_list;		/* chained list of regions in this transaction not cleared on tp_restart */
GBLREF	trans_num		local_tn;		/* transaction number for THIS PROCESS */
GBLREF	uint4			dollar_tlevel, dollar_trestart, t_err;
GBLREF	unsigned char		*msp, *stackbase, *stacktop, t_fail_hist[CDB_MAX_TRIES], *tpstackbase, *tpstacktop;
GBLREF	unsigned int		t_tries;
GBLREF	stack_frame		*lks_this_cmd_fp;
GBLREF	unsigned short		lks_this_cmd;
#ifdef GTM_TRIGGER
GBLREF	int			tprestart_state;	/* When triggers restart, multiple states possible. See tp_restart.h */
GBLREF	mval			dollar_ztslate;
GBLREF	mval			dollar_ztwormhole;	/* Previous value (mval) restored on restart */
LITREF	mval			literal_null;
#endif
GBLREF	int4			tstart_gtmci_nested_level;

error_def(ERR_GVFAILCORE);
error_def(ERR_GVIS);
error_def(ERR_REPLONLNRLBK);
error_def(ERR_TLVLZERO);
error_def(ERR_TPFAIL);
error_def(ERR_TPRESTART);
error_def(ERR_TPRETRY);
error_def(ERR_TRESTLOC);
error_def(ERR_TRESTNEW);
error_def(ERR_TRESTNOT);

CONDITION_HANDLER(tp_restart_ch)
{
	START_CH(TRUE);
	GTMTRIG_ONLY(DBGTRIGR((stderr, "tp_restart_ch: ERROR!! unwinding C frame to return. Error is %d, tprestart_state is %d\n",
			       arg, tprestart_state)));
	/* It is possible that dollar_tlevel at the time of the ESTABLISH_RET was higher than the current dollar_tlevel.
	 * This is because tp_unwind could have decreased dollar_tlevel. Even though dollar_tlevel before the UNWIND done
	 * below is not the same as that at ESTABLISH_RET time, the flow of control happens correctly so tp_restart eventually
	 * bubbles back to the op_tstart at $tlevel=1 and resumes execution. So treat this as an exception and adjust
	 * active_ch->dollar_tlevel so it is in sync with the current dollar_tlevel. This prevents an assert failure in UNWIND.
	 * START_CH would have done a active_ch-- so we need a active_ch[1] to get at the desired active_ch.
	 */
	assert(active_ch[1].dollar_tlevel >= dollar_tlevel);
	DEBUG_ONLY(active_ch[1].dollar_tlevel = dollar_tlevel;)
	UNWIND(NULL, NULL);
}

int tp_restart(int newlevel, boolean_t handle_errors_internally)
{
	boolean_t		reset_clues_done = FALSE;
	boolean_t		tp_tend_status, symval_restored;
	enum cdb_sc		status;
	int			tprestart_rc, len, restart_err;
	int4			num_closed = 0;
	gd_region		*restart_reg, *reg;
	gv_namehead		*gvt;
	jnlpool_addrs_ptr_t	save_jnlpool;
	mstr			gvname_mstr, reg_mstr;
	mv_stent		*mvc;
	mval			beganHere;
	symval			*sym;
	sgmnt_addrs		*csa, *jpl_csa;
	tp_frame		*tf, *lvl_tf;
	tp_region		*tr;
	unsigned char		buff[MAX_ZWR_KEY_SZ], *end, fail_hist[RESTART_CODE_EXPANSION_FACTOR];
	unsigned char		start_pos[MAX_ENTRYREF_LEN], fail_pos[MAX_ENTRYREF_LEN], *start_end, *fail_end, *addr;
	stack_frame		*fp;
	unsigned int		c, hist_index, local_t_tries;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	tprestart_rc = 0;
	/* Some callers of "tp_restart" want this function to return with an error code instead of issue an rts_error
	 * if there is an error inside tp_restart. The SIGNAL macro is supposed to reflect the error code in that
	 * case and the caller handles this error code accordingly after tp_restart returns.  For those callers,
	 * establish the "tp_restart_ch" condition handler to catch all errors. For the remaining callers, any errors
	 * inside tp_restart will invoke whatever parent condition handler is active at that point.
	 *
	 * The reason why a few callers prefer this inside-tprestart error handling is because they are already a
	 * condition/error handler (e.g. mdb_condition_handler) when they invoke tp_restart and do not want another
	 * rts_error to happen inside tp_restart and trigger any other condition/error handlers that can alter the
	 * flow of control elsewhere until this condition handler returns.
	 */
	if (handle_errors_internally)
	{	/* Currently, the only callers of tp_restart with handle_errors_internally set to TRUE are
		 * "mdb_condition_handler", "updproc.c" and "mupip_recover.c". All of those have SIGNAL set
		 * to ERR_TPRETRY so assert that. This is one way of protecting against a new caller of tp_restart
		 * inadvertently using a TRUE value for "handle_errors_internally". One reason for being paranoid
		 * about the TRUE usage is for example in gv_trigger.c, if tp_restart is incorrectly invoked with
		 * TRUE as the second paramter, it will result in indefinite number of cores on a broken database.
		 */
		assert(ERR_TPRETRY == SIGNAL);
		ESTABLISH_RET(tp_restart_ch, tprestart_rc);
	}
	assert(1 == newlevel);
	if (!dollar_tlevel)
	{
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_TLVLZERO);
		return 0; /* for the compiler only -- never executed */
	}
	DBGTRIGR((stderr, "tp_restart: Entry state: %d\n", tprestart_state));
	save_jnlpool = jnlpool;
	if (TPRESTART_STATE_NORMAL == tprestart_state)
	{	/* A restart unwinds the M stack level by level down to the MVST_TPHOLD mv_stent of the outermost TSTART. At each
		 * level that restores local variables, and at the outermost level, the symbol table in use at the TSTART of that
		 * level must again be the current one when the unwind reaches the MVST_TPHOLD mv_stent of that level (see
		 * "tp_unwind_restlv()"). An argumentless or exclusive NEW done after that TSTART in a frame that does not count
		 * as a stack level (e.g. a Direct Mode line) puts the MVST_STAB mv_stent for its new symbol table on an older
		 * frame (see "symbinit"), below that MVST_TPHOLD, where the unwind does not reach. Find the symbol table that
		 * the unwind would leave current at each such level, and if it is not the one in use at its TSTART, issue an
		 * error before anything is changed so the transaction remains as it was.
		 */
		tf = (tp_frame *)(tpstackbase - SIZEOF(tp_frame));	/* tp_frame of the outermost TSTART */
		/* Each MVST_STAB mv_stent that the unwind will reach makes the symbol table that was current before its NEW
		 * ("last_tab") current again. Follow that chain from the current symbol table, level by level from the
		 * innermost, to find the one the unwind would leave current at the MVST_TPHOLD of each level, and, for a level
		 * that restores local variables and for the outermost level, compare it with the one in use at its TSTART.
		 */
		sym = curr_symval;
		mvc = mv_chain;
		symval_restored = TRUE;
		for (lvl_tf = tp_pointer; NULL != lvl_tf; lvl_tf = lvl_tf->old_tp_frame)
		{
			assert((NULL != lvl_tf->old_tp_frame) || (tf == lvl_tf));	/* the last level is the outermost */
			for ( ; mvc < lvl_tf->mvc; mvc = (mv_stent *)(mvc->mv_st_next + (char *)mvc))
			{
				if ((MVST_STAB == mvc->mv_st_type) && (sym == mvc->mv_st_cont.mvs_stab))
					sym = sym->last_tab;
			}
			if (((lvl_tf == tf) || (NULL != lvl_tf->vars)) && (sym != lvl_tf->sym))
			{
				symval_restored = FALSE;
				break;
			}
		}
		if (!symval_restored)
		{	/* At that level, the unwind would not get back to the symbol table in use at its TSTART. This happens
			 * when a NEW done after the TSTART, in a frame that does not count as a stack level, put the MVST_STAB
			 * mv_stent, which undoes it, on an older frame (see "symbinit"), past the MVST_TPHOLD of that level
			 * where the unwind stops, so the unwind cannot undo that NEW.
			 */
			restart_err = ERR_TRESTNEW;
		} else if (tf->dmode_uncounted_fp)
		{	/* The outermost TSTART was done in Direct Mode on top of a frame that does not count as a stack level
			 * (see comment in "op_tstart()" where "dmode_uncounted_fp" is set), where the restart cannot resume.
			 */
			restart_err = ERR_TRESTNOT;
		} else
			restart_err = 0;
		if (restart_err)
		{	/* Issue the error, with TRESTLOC when M code is running, as the TRESTNOT code below does. Nothing has
			 * been changed yet, so the transaction is left as it was.
			 */
			if (IS_MCODE_RUNNING)
			{	/* The TRESTNOT code gets the TSTART position from "getzposition" after the unwind. Nothing is
				 * unwound here, so find it the way "getzposition" would after unwinding to the frame of the
				 * outermost TSTART ("tf"), which TRESTLOC reports as the transaction start even when the check
				 * failed at an inner level: the restart point in that frame if it is in the frame's routine, or
				 * else the current position in the nearest older frame whose routine it is in (e.g. for a TSTART
				 * done in Direct Mode).
				 */
				start_end = start_pos;
				for (fp = tf->fp; NULL != fp; fp = fp->old_frame_pointer)
				{
					addr = (fp == tf->fp) ? tf->restart_pc : fp->mpc;
					if (ADDR_IN_CODE(addr, fp->rvector))
					{
						start_end = symb_line(addr, start_pos, MAX_ENTRYREF_LEN, NULL, fp->rvector);
						break;
					}
				}
				/* The current position, where the restart is attempted */
				fail_end = get_symb_line(fail_pos, MAX_ENTRYREF_LEN, NULL, NULL);
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(1) restart_err);		/* Separate msgs so we get both */
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_TRESTLOC, 4, start_end - start_pos, start_pos,
					fail_end - fail_pos, fail_pos);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(8) restart_err, 0, ERR_TRESTLOC, 4,
					start_end - start_pos, start_pos, fail_end - fail_pos, fail_pos);
			} else
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) restart_err);
			return 0; /* for the compiler only -- never executed */
		}
	}
	if (TPRESTART_STATE_NORMAL == tprestart_state)
	{	/* Only do if a normal invocation - otherwise we've already done this code for this TP restart */
		/* Increment restart counts for each region in this transaction */
		for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
		{
			reg = tr->reg;
			if (reg->open)
			{
				csa = &FILE_INFO(reg)->s_addrs;
				switch (dollar_trestart)
				{
					case 0:
						INCR_GVSTATS_COUNTER(csa, csa->nl, n_tp_tot_retries_0, 1);
						break;
					case 1:
						INCR_GVSTATS_COUNTER(csa, csa->nl, n_tp_tot_retries_1, 1);
						break;
					case 2:
						INCR_GVSTATS_COUNTER(csa, csa->nl, n_tp_tot_retries_2, 1);
						break;
					case 3:
						INCR_GVSTATS_COUNTER(csa, csa->nl, n_tp_tot_retries_3, 1);
						break;
					default:
						INCR_GVSTATS_COUNTER(csa, csa->nl, n_tp_tot_retries_4, 1);
						break;
				}
			} else
			{
				assert(cdb_sc_needcrit == t_fail_hist[t_tries]);
				assert(!num_closed);	/* we can have at the most 1 region not opened in the whole tp_reg_list */
				num_closed++;
			}
		}
		status = t_fail_hist[t_tries];
		TREF(prev_t_tries) = t_tries;
		/* Even though rollback and recover operate standalone, there are certain kind of restarts that can still happen due
		 * to white box test cases. Assert accordingly.
		 */
		assert(!mupip_jnl_recover || WB_COMMIT_ERR_ENABLED ||
				(WBTEST_TP_HIST_CDB_SC_BLKMOD == ydb_white_box_test_case_number));
		if ((CDB_STAGNATE <= t_tries)
			|| (TREF(tprestart_syslog_delta) && (((TREF(tp_restart_count)) < TREF(tprestart_syslog_first))
			|| (0 == ((TREF(tp_restart_count) - TREF(tprestart_syslog_first) + 1) % TREF(tprestart_syslog_delta))))))
		{
			gvt = TAREF1(tp_fail_hist, t_tries);
			if ((CDB_STAGNATE <= t_tries) && ((NULL == gvt) || (NULL == gvt->gd_csa)))
				gvt = gv_target;
			if ((NULL == gvt) || (NULL == gvt->gd_csa))
			{
				gvname_mstr.addr = (char *)gvname_unknown;
				gvname_mstr.len = gvname_unknown_len;
			} else if (gvt->gd_csa->dir_tree == gvt)
			{
				gvname_mstr.addr = (char *)gvname_dirtree;
				gvname_mstr.len = gvname_dirtree_len;
			} else if ((cdb_sc_blkmod != status) || (tp_blkmod_tp_tend == TREF(blkmod_fail_type))
								|| (tp_blkmod_op_tcommit == TREF(blkmod_fail_type)))
			{	/* This is
				 *   a) NOT a blkmod restart (i.e. a TP_TRACE_HIST call before or during TCOMMIT) OR
				 *   b) a BLKMOD restart with type tp_blkmod_tp_tend (i.e. a TP_TRACE_HIST_MOD call from "tp_tend")
				 *      (note that we cannot check TREF(blkmod_fail_type) unless it is a cdb_sc_blkmod).
				 *   c) a BLKMOD restart with type tp_blkmod_op_tcommit (i.e. a TP_TRACE_HIST_MOD call from
				 *	"t_qread" inside "op_tcommit").
				 * In case (a), "gv_currkey" makes sense if the TP_TRACE_HIST call was done in "t_retry" but
				 *	does not make sense if the TP_TRACE_HIST call was done in "tp_tend" (i.e. TCOMMIT time).
				 *	Since most restarts in case (a) are expected to happen in "tp_tend", it is not considered
				 *	worth the time (at least now) to enhance TP_TRACE_HIST to pass gv_currkey from each
				 *	individual caller and store it in a global and use that later in "tp_restart" for the
				 *	TPRESTART message.
				 * In case (b) and (c), we are in TCOMMIT and at that time "gv_currkey" does not make sense.
				 * Therefore, in all these cases, we only provide the unsubscripted global name of interest
				 *	in the TPRESTART syslog message.
				 *
				 * Note: At TCOMMIT time, we are looking at a list of blocks for validation with no specific
				 *	current search key like is the case in database operations before TCOMMIT.
				 *	Hence the "does not make sense" notion.
				 */
				gvname_mstr = gvt->gvname.var_name;
			} else
			{
				if (0 == gvt->clue.end)
				{	/* the clue has been invalidated - just use the unsubscripted name */
					assert(NULL != &gvt->gvname);
					gvname_mstr.addr = gvt->gvname.var_name.addr;
					gvname_mstr.len = gvt->gvname.var_name.len;
				} else
				{
					if (NULL == (end = format_targ_key(buff, MAX_ZWR_KEY_SZ, (gv_key *)&gvt->clue, TRUE)))
						end = &buff[MAX_ZWR_KEY_SZ - 1];
					assert(buff[0] == '^');
					gvname_mstr.addr = (char*)(buff + 1);
					gvname_mstr.len = end - buff - 1;
				}
			}
		}
		if (TREF(tprestart_syslog_delta) && (((TREF(tp_restart_count))++ < TREF(tprestart_syslog_first))
			|| (0 == ((TREF(tp_restart_count) - TREF(tprestart_syslog_first)) % TREF(tprestart_syslog_delta)))))
		{
			assert(0 == cdb_sc_normal);
			if (cdb_sc_normal == status)
				t_fail_hist[t_tries] = '0';	/* temporarily reset just for pretty printing */
			restart_reg = TAREF1(tp_fail_hist_reg, t_tries);
			if (NULL != restart_reg)
			{
				reg_mstr.len = restart_reg->dyn.addr->fname_len;
				reg_mstr.addr = (char *)restart_reg->dyn.addr->fname;
			} else
			{
				reg_mstr.len = 0;
				reg_mstr.addr = NULL;
			}
			caller_id_flag = FALSE;		/* don't want caller_id in the operator log */
			if (IS_GTM_IMAGE)
				getzposition(TADR(tp_restart_entryref));
			else
			{
				(TREF(tp_restart_entryref)).mvtype = MV_STR;
				(TREF(tp_restart_entryref)).str.addr = NULL;
				(TREF(tp_restart_entryref)).str.len = 0;
			}
			caller_id_flag = TRUE;
			for (c = local_t_tries = 0; local_t_tries <= t_tries; )	/* Note: local_t_tries++ happens inside loop body */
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
			if (cdb_sc_blkmod != status)
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(18) ERR_TPRESTART, 16, reg_mstr.len, reg_mstr.addr,
					c, &fail_hist, &(TAREF1(t_fail_hist_blk, t_tries)), gvname_mstr.len,
					gvname_mstr.addr, 0, 0, 0, tp_blkmod_nomod,
					(NULL != sgm_info_ptr) ? sgm_info_ptr->num_of_blks : 0,
					(NULL != sgm_info_ptr) ? sgm_info_ptr->cw_set_depth : 0, &local_tn,
					(TREF(tp_restart_entryref)).str.len, (TREF(tp_restart_entryref)).str.addr);
			} else
			{
				assert((tp_blkmod_nomod < TREF(blkmod_fail_type)) && (n_tp_blkmod_types > TREF(blkmod_fail_type)));
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(18) ERR_TPRESTART, 16, reg_mstr.len, reg_mstr.addr,
					c, &fail_hist, &(TAREF1(t_fail_hist_blk, t_tries)), gvname_mstr.len,
					gvname_mstr.addr, n_pvtmods, n_blkmods, TREF(blkmod_fail_level), TREF(blkmod_fail_type),
					sgm_info_ptr->num_of_blks, sgm_info_ptr->cw_set_depth, &local_tn,
					(TREF(tp_restart_entryref)).str.len, (TREF(tp_restart_entryref)).str.addr);
			}
			TAREF1(tp_fail_hist, t_tries) = NULL;
			TAREF1(tp_fail_hist_reg, t_tries) = NULL;
			if ('0' == t_fail_hist[t_tries])
				t_fail_hist[t_tries] = cdb_sc_normal;	/* get back to where it was */
			n_pvtmods = n_blkmods = 0;
		}
		/* Should never come here with a normal restart code */
		assert(cdb_sc_normal != status);
#		ifdef DEBUG
		TAREF1(tp_restart_failhist_arry, (TREF(tp_restart_failhist_indx))++) = status;
		if (FAIL_HIST_ARRAY_SIZE <= TREF(tp_restart_failhist_indx))
			TREF(tp_restart_failhist_indx) = 0;
		TRACE_TRANS_RESTART(status);
#		endif
		/* the following code is similar, but not identical, to code in t_retry,
		 * which should also be maintained in parallel
		 */
		switch (status)
		{
			case cdb_sc_helpedout:
				assert(is_final_retry_code(status));
				csa = sgm_info_ptr->tp_csa;
				if (dba_bg == csa->hdr->acc_meth)
				{
					if (!csa->now_crit)
					{	/* The following grab/rel crit logic is purely to ensure that wcs_recover
						 * gets called if needed. This is because we saw wc_blocked to be TRUE in
						 * tp_tend and decided to restart.
						 */
						assert(!csa->hold_onto_crit);
						grab_crit(sgm_info_ptr->gv_cur_region, WS_52);
						rel_crit(sgm_info_ptr->gv_cur_region);
					} else
					{	/* Some non-crit holding process set wc_blocked to TRUE causing us to
						 * restart even though we held crit. Most likely phase2 commit or a
						 * process in wcs_wtstart encountered an error. In any case, need to run
						 * cache-recovery to fix the shared memory structures. Since we hold crit,
						 * so no need to grab/rel crit. Call wcs_recover right away.
						 */
						assert(!csa->hold_onto_crit || jgbl.onlnrlbk);
						DEBUG_ONLY(TREF(ok_to_call_wcs_recover) = TRUE);
						wcs_recover(sgm_info_ptr->gv_cur_region);
						DEBUG_ONLY(TREF(ok_to_call_wcs_recover) = FALSE);
					}
				} else
				{
					assert(dba_mm == csa->hdr->acc_meth);
					wcs_recover(sgm_info_ptr->gv_cur_region);
				}
				if (CDB_STAGNATE > t_tries)
				{
					t_tries++;
					break;
				}
#				ifdef DEBUG
				if (0 <= TREF(tp_restart_dont_counts))	/* skip increment on negative from TPNOTACID */
					(TREF(tp_restart_dont_counts))++;
#				endif
				/* WARNING - fallthrough !!! */
			case cdb_sc_needcrit:
				/* Here when a final (4th) attempt has failed with a need for crit in some routine. The
				 * assumption is that the previous attempt failed somewhere before transaction end
				 * therefore tp_reg_list did not have a complete list of regions necessary to complete the
				 * transaction and therefore not all the regions have been locked down. The new region (by
				 * virtue of it having now been referenced) has been added to tp_reg_list so all we need
				 * now is a retry.
				 */
				assert(is_final_retry_code(status));
				assert(CDB_STAGNATE == t_tries);
				for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
				{	/* regions might not have been opened if we t_retried in "gvcst_init". dont
					 * rel_crit in that case.
					 */
					reg = tr->reg;
					if (reg->open)
					{
						DEBUG_ONLY(csa = &FILE_INFO(reg)->s_addrs;)
						assert(!csa->hold_onto_crit);
						rel_crit(reg);  /* to ensure deadlock safe order, release all regions
								 * before retry */
					}
				}
#				ifdef DEBUG
					/* The journal pool crit lock is currently obtained only inside commit logic at
					 * which point we will never signal a cdb_sc_needcrit restart code.
					 * So no need to verify if we need to release crit there. Assert this though.
					 */
					if (jnlpool_head)
					{	/* at least one jnlpool setup */
						for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
						{
							reg = tr->reg;
							if (reg->open)
							{
								csa = &FILE_INFO(reg)->s_addrs;
								assert(csa);
								assert(jnlpool);
								if (csa && csa->jnlpool && (csa->jnlpool != jnlpool))
									jnlpool = csa->jnlpool;
								if (jnlpool && jnlpool->jnlpool_dummy_reg
									&& jnlpool->jnlpool_dummy_reg->open)
								{
									jpl_csa = &FILE_INFO(jnlpool->jnlpool_dummy_reg)->s_addrs;
									assert(!jpl_csa->now_crit);
								}
							}
						}
					}
#				endif
				/* If retry due to M-locks, sleep so needed locks have a chance to get released */
				break;
			case cdb_sc_reorg_encrypt:
				assert(is_final_retry_code(status));
				/* Even though the failure code is "cdb_sc_reorg_encrypt", it is possible
				 * "process_reorg_encrypt_restart" was already called from "t_qread" which then
				 * returned "cdb_sc_reorg_encrypt" that ended up in tp_restart. "reorg_encrypt_restart_csa" would
				 * have been reset to NULL after opening the new keys in that case so no need to call it again.
				 */
				if (NULL != reorg_encrypt_restart_csa)
				{
#					ifdef DEBUG
					/* Assert "reorg_encrypt_restart_csa" is present in the tp_reg_list AND all regions
					 * are either locked down or not (i.e. reorg_encrypt_restart_csa->now_crit is a good
					 * indicator of whether we need to release crit on all regions or not before doing
					 * the "process_reorg_encrypt_restart" invocation.
					 */
					for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
					{
						reg = tr->reg;
						csa = (sgmnt_addrs *)&FILE_INFO(reg)->s_addrs;
						assert(csa->now_crit == reorg_encrypt_restart_csa->now_crit);
						if (csa == reorg_encrypt_restart_csa)
							break;
					}
					assert(NULL != tr);
#					endif
					if (!reorg_encrypt_restart_csa->now_crit)
					{
						process_reorg_encrypt_restart();
						assert(NULL == reorg_encrypt_restart_csa);
					} else
					{	/* We are holding crit and need to do "process_reorg_encrypt_restart" (possible
						 * if we noticed the "cdb_sc_reorg_encrypt" restart in the 2nd retry in "tp_tend".
						 * In this case, we need to release crit to avoid heavyweight encryption handle
						 * open operations inside crit. And need to reobtain crit afterwards. The
						 * existing function "tp_crit_all_regions" does exactly that (by invoking
						 * "grab_crit_encr_cycle_sync").
						 */
						for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
							rel_crit(tr->reg);
						process_reorg_encrypt_restart();
						assert(NULL == reorg_encrypt_restart_csa);
						tp_tend_status = tp_crit_all_regions();
						assert(FALSE != tp_tend_status);
					}
				}
				/* WARNING - fallthrough !!! */
			/* Journaling might get turned off in the final retry INSIDE crit while trying to flush journal buffer or
			 * during extending the journal file (due to possible disk issues) in which case we will come here with
			 * t_tries = CDB_STAGNATE and failure status set to cdb_sc_jnlclose
			 */
			case cdb_sc_jnlclose:
			/* cdb_sc_jnlstatemod is expected in final retry because csa->jnl_state is noted from csd->jnl_state only
			 * if they are different INSIDE crit. Therefore it is possible that in the final retry one might start with
			 * a stale value of csa->jnl_state which will be noticed only in t_end just before commit as a result of
			 * which we would restart. Such a restart is okay (instead of the checking for jnl state change during the
			 * beginning of final retry) since jnl state changes are considered infrequent that too in the final retry
			 */
			case cdb_sc_jnlstatemod:
			/* cdb_sc_onln_rlbk[1,2] are possible in the final retry. See comment below that explains why. So, decrement
			 * t_tries to account for later increment
			 */
			case cdb_sc_onln_rlbk1:
			case cdb_sc_onln_rlbk2:
			case cdb_sc_instancefreeze:
			case cdb_sc_gvtrootmod2:
			case cdb_sc_gvtrootnonzero:
			case cdb_sc_optrestart:
			/* Note: No additional action needed for "cdb_sc_phase2waitfail" since if we are in the final retry,
			 * we would have set wc_blocked (as part of the SET_WC_BLOCKED_FINAL_RETRY_IF_NEEDED call done
			 * in t_retry/tp_tend/op_tcommit) and the "tp_crit_all_regions" call done below will call
			 * "grab_crit" & "wcs_recover" which will fix the phase2-commit/non-zero-"cr->in_tend" issue.
			 */
			case cdb_sc_phase2waitfail:
			/* cdb_sc_wcs_recover is possible in final retry in TP (see comment in "tp_hist" */
			case cdb_sc_wcs_recover:
				assert(is_final_retry_code(status));
				if (CDB_STAGNATE <= t_tries)
				{
					t_tries--;
#					ifdef DEBUG
					if (0 <= TREF(tp_restart_dont_counts))	/* skip increment on negative from TPNOTACID */
						(TREF(tp_restart_dont_counts))++;
#					endif
				}
				if (cdb_sc_instancefreeze == status)
				{
					assert(!(TREF(defer_instance_freeze) & DEFER_FREEZES));
					WAIT_FOR_REPL_INST_UNFREEZE_NOCSA;
				}
				/* fall through */
			default:
				if (CDB_STAGNATE < ++t_tries)
				{
					assert(!is_final_retry_code(status));
					hist_index = t_tries;
					t_tries = 0;
					assert(NULL != sgm_info_ptr);
					csa = sgm_info_ptr->tp_csa;
					assert(NULL != csa);
					assert(0 != have_crit(CRIT_HAVE_ANY_REG)); /* we should still be holding crit */
					assert(ydb_white_box_test_case_enabled
					    && (WBTEST_TP_HIST_CDB_SC_BLKMOD == ydb_white_box_test_case_number));
					send_msg_csa(CSA_ARG(csa) VARLSTCNT(11) ERR_TPFAIL, 0, t_err, 2, hist_index, t_fail_hist,
						ERR_GVIS, 2, gvname_mstr.len, gvname_mstr.addr, ERR_GVFAILCORE);
					/* Generate core only if not triggering this codepath using white-box tests */
					DEBUG_ONLY(
						if (!ydb_white_box_test_case_enabled
						    || (WBTEST_TP_HIST_CDB_SC_BLKMOD != ydb_white_box_test_case_number))
					)
							gtm_fork_n_core();
					if (save_jnlpool != jnlpool)
						jnlpool = save_jnlpool;
					rts_error_csa(CSA_ARG(csa) VARLSTCNT(10) ERR_TPFAIL, 0, t_err, 2, hist_index, t_fail_hist,
						      ERR_GVIS, 2, gvname_mstr.len, gvname_mstr.addr);
					return 0; /* for the compiler only -- never executed */
				} else
				{
					/* Yield the CPU so that the restarting process does not block the crit holder
					 * 	and/or other processes (referencing potentially non-intersecting database
					 * 	regions) in case they are waiting for the CPU. This is done using the
					 * 	rel_quant function.
					 * As of this writing, this operates only between the 2nd and 3rd tries;
					 * The 2nd is fast with the assumption of coincidental conflict in an attempt
					 * 	to take advantage of the buffer state created by the 1st try.
					 * The next to last try is not followed by a rel_quant as it may leave the buffers
					 * 	locked, to reduce live lock and deadlock issues.
					 * With only 4 tries that leaves only the "middle" for rel_quant.
					 * This seems like a legitimate rel_quant
					 */
					if ((CDB_STAGNATE - 1) == t_tries)
						rel_quant();
				}
		}
		assert(NULL == reorg_encrypt_restart_csa);
		if ((CDB_STAGNATE <= t_tries))
		{	/* If there are any regions that haven't yet been opened, open them before attempting for crit on
			 * all. Since we don't hold any crit locks now, we can rest assured this cannot cause a deadlock.
			 * The only exception (to holding crit) currently is mupip journal rollback/recovery if online when
			 * we will be holding crit on all regions but in that case we should NOT have restarted in the first
			 * place as all the concurrent GT.M processes will be hung waiting for crit. The only exception is
			 * if some process set wc_blocked outside crit and we restarted to do cache recovery (which is asserted
			 * above)
			 */
			if (num_closed)
			{
				for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
				{	/* to open region use gv_init_reg() instead of "gvcst_init" since that does extra
					 * manipulations with gv_keysize, gv_currkey and gv_altkey.
					 */
					reg = tr->reg;
					if (!reg->open)
					{
						gv_init_reg(reg);
						assert(reg->open);
					}
				}
				DBG_CHECK_TP_REG_LIST_SORTING(tp_reg_list);
			}
			DEBUG_ONLY(TREF(ok_to_call_wcs_recover) = TRUE);
			if (!jgbl.onlnrlbk)
				tp_tend_status = tp_crit_all_regions();	/* grab crits on all regions */
			/* else online rollback in which case we already hold crit on all regions */
			/* It is possible we came into tp_restart to handle a different restart code but as part of the final
			 * retry detected an Online Rollback. If so, we shouldn't go into the final retry with this out-of-sync
			 * state as tp_tend will detect this out-of-sync during validation causing restart in the final
			 * retry resulting in TPFAIL. So, check for a concurrent Online Rollback and handle it if needed. It is
			 * enough to check any region as Online Rollback will increment the cycle field ON all the regions
			 * unconditionally
			 */
			if (cs_addrs_list && MISMATCH_ONLN_RLBK_CYCLES(cs_addrs_list, cs_addrs_list->nl))
			{	/* We came in to handle a different restart code in the penultimate retry and grab_crit before going
				 * to final retry. As part of grabbing crit, we detected an online rollback. Although we could treat
				 * this as just an online rollback restart and handle it by syncing cycles, but by doing so, we will
				 * lose the information that an online rollback happened when we go back to gvcst_{put,kill}. This
				 * is usually fine except when we are in implicit TP (due to triggers). In case of implicit TP,
				 * gvcst_{put,kill} has specific code to handle online rollback differently than other restart codes
				 * Because of this reason, we don't want to sync cycles but instead continue with the final retry.
				 * t_end/tp_tend/tp_hist will notice the cycle mismatch and will restart (once more) in final retry
				 * with the appropriate cdb_sc code which gvcst_put/gvcst_kill will intercept and act accordingly.
				 * Even if we are not syncing cycles, we need to reset the clues and root block numbers so that we
				 * proceeds smoothly in the final retry.
				 */
				RESET_ALL_GVT_CLUES;
				reset_clues_done = TRUE;
			}
			DEBUG_ONLY(TREF(ok_to_call_wcs_recover) = FALSE);
			assert(FALSE != tp_tend_status);
			/* pick up all MM extension information */
			for (tr = tp_reg_list; NULL != tr; tr = tr->fPtr)
			{
				reg = tr->reg;
				if (dba_mm == REG_ACC_METH(reg))
				{
					TP_CHANGE_REG_IF_NEEDED(reg);
					MM_DBFILEXT_REMAP_IF_NEEDED(cs_addrs, gv_cur_region);
				}
				csa = (sgmnt_addrs *)&FILE_INFO(reg)->s_addrs;
				if (MISMATCH_ROOT_CYCLES(csa, csa->nl) && !reset_clues_done)
				{
					RESET_ALL_GVT_CLUES;
					reset_clues_done = TRUE;
				}
			}
		}
	} else
		status = LAST_RESTART_CODE;
	DBGTRIGR((stderr, "tp_restart: past initial normal state processing\n"));
	/* The below code to determine the rollback point depends on tp_frame sized blocks being pushed on the TP
	 * stack. If ever other sized blocks are pushed on, a different method will need to be found.
	 */
	assert(0 == ((tpstackbase - (unsigned char *)tp_pointer) % SIZEOF(tp_frame))); /* Simple check for above condition */
	tf = (tp_frame *)(tpstackbase - SIZEOF(tp_frame));
	assert(NULL != tf);
	assert(tpstacktop < (unsigned char *)tf);
	if (TPRESTART_STATE_NORMAL == tprestart_state)
	{	/* Only if normal tp_restart call - else we've already done this for this tp_restart */
		/* Before we get too far unwound here, if this is a nonrestartable transaction,
		 * let's record where we are for the message later on.
		 */
		if (FALSE == tf->restartable && IS_MCODE_RUNNING)
			getzposition(TADR(tp_restart_entryref));
		/* Do a rollback type cleanup (invalidate gv_target clues of read as well as updated blocks) */
		tp_clean_up(TP_RESTART);
		/* Note: At this point, we are ready to begin the next retry. While we can sync the trigger cycles now to avoid
		 * further restarts, we don't need to because tp_set_sgm (done for each region that is updated in a TP transaction)
		 * does the syncing anyways.
		 */
		assert(cdb_sc_normal != status);
		switch (status)
		{
			case cdb_sc_gvtrootmod2:	/* restarted due to MUPIP REORG moving root blocks */
				RESET_ALL_GVT_CLUES;
				break;
			case cdb_sc_onln_rlbk1:		/* restarted due to online rollback */
			case cdb_sc_onln_rlbk2:
				RESET_ALL_GVT_CLUES;
				if (IS_MCODE_RUNNING && (cdb_sc_onln_rlbk2 == status))
					(TREF(dollar_zonlnrlbk))++;
				break;
			default:
				break;
		}
	}
	assert(tstart_gtmci_nested_level <= TREF(gtmci_nested_level));
	if (TPRESTART_STATE_TPUNW >= tprestart_state)
	{	/* Either this is a normal tp_restart call or we ran into a trigger base frame while "tp_unwind"
		 * was running which required M and C stack unwinding before we could proceed so this call is
		 * being restarted.
		 */
		/* Note that this form of "tp_unwind" will not only unwind the TP stack but also most if not all of
		 * the M stackframe and mv_stent chain as well.
		 */
		GTMTRIG_ONLY(DBGTRIGR((stderr, "tp_restart: Beginning state 0/1 processing (state %d)\n", tprestart_state)));
		/* Execution resumes at the outermost TSTART, which abandons a LOCK command or SimpleAPI lock call in progress
		 * unless the TSTART is in a frame newer than that of the LOCK (for example in an extrinsic that a lock name
		 * calls). Do this before "tp_unwind", which keeps the list entries of the lock names of a LOCK in progress
		 * and deletes the other entries of lock names that are not granted.
		 */
		ABANDON_LOCK_CMD_UNLESS_RESUMED(tf->fp);
		tp_unwind(newlevel, RESTART_INVOCATION, &tprestart_rc);
		assert(dollar_tlevel == newlevel);	/* tp_unwind would have set this */
		assert(tf == tp_pointer);	/* Needs to be true for now. Revisit when can restart to other than newlevel == 1 */
		assert(NULL == tf->old_tp_frame);	/* this is indeed the outermost TSTART */
		tf->trans2big_reg = NULL;	/* the restart redoes all the updates of the transaction */
		gd_header = tf->gd_header;
		gv_target = tf->orig_gv_target;
		gv_cur_region = tf->gd_reg;
		TP_CHANGE_REG(gv_cur_region);
		assert(NULL != tf->orig_key);
		if (NULL != gv_currkey)
			COPY_KEY(gv_currkey, tf->orig_key);
		/* The restart restores "gv_currkey" but not the local variables that the TSTART does not name, so a reference
		 * that the compiler optimized relative to the reference at the TSTART could reuse a subscript that came from a
		 * local variable with a different value now. So disable the naked reference optimization until the next
		 * "op_gvname()".
		 */
		SET_GV_NAMENAKED_STATE(NAMENAKED_UNKNOWNREFERENCE);
		DBG_CHECK_GVTARGET_GVCURRKEY_IN_SYNC(CHECK_CSA_TRUE);
		assert(-1 != tf->extnam_str.len);
		len = tf->extnam_str.len;
		if (len)
		{
			assert(TREF(gv_extname_size) >= len);
			memcpy(extnam_str.addr, (TREF(gv_tporig_extnam_str)).addr, len);
		}
		extnam_str.len = len;
		/* Maintenance of SFF_NORET_VIA_MUMTSTART stack frame flag:
		 * - Set by gtm_trigger when trigger base frame is created. Purpose to prevent MUM_TSTART from restarting
		 *   a frame making a call-in to a trigger (flag is checked in MUM_TSTART macro) because the mpc in the
		 *   stack frame is not the return point to the frame, which is only available in the C stack.
		 * - Both TP restart and error handling unwinds can use MUM_TSTART to restart frame.
		 * - TP restart changes the mpc to the proper address (where TSTART was done) before invoking MUM_TSTART. We allow
		 *   this by shutting the SFF_NORET_VIA_MUMTSTART flag off when mpc is changed.
		 * - For TSTARTs done implcitly by triggers, MUM_TSTART would break things so we do not turn off the flag
		 *   for that type.
		 */
		if (!tf->implicit_tstart)
		{	/* SFF_NORET_VIA_MUMTSTART validation:
			 * - This is not a trigger-initiated implicit TSTART.
			 * - If the flag is is not on, no further checks. Turning off flag is unconditional for best performance.
			 * - If flag is on, verify the address in the stack frame is in fact being modified so it points to
			 *   a TSTART instead of the (currently) trigger call point.
			 */
			assert(!(tf->fp->flags & SFF_NORET_VIA_MUMTSTART) || (tf->fp->mpc != tf->restart_pc));
			tf->fp->flags &= SFF_NORET_VIA_MUMTSTART_OFF;
			DBGTRIGR((stderr, "tp_restart: Removing SFF_NORET_VIA_MUMTSTART in frame 0x"lvaddr"\n", tf->fp));
		}
		tf->fp->mpc = tf->restart_pc;
		tf->fp->ctxt = tf->restart_ctxt;
	} else
		assert(TPRESTART_STATE_MSTKUNW == tprestart_state);
	/* From here on, all states run */
	/* Make sure everything else added to the stack since the transaction started is unwound. Note this loop only
	 * has work to do if there were NO local vars to restore. Otherwise tp_unwind would have already unwound the
	 * stack for us.
	 */
	GTMTRIG_ONLY(DBGTRIGR((stderr, "tp_restart: beginning frame unwinds (state %d)\n", tprestart_state)));
	while (frame_pointer < tf->fp)
	{
		if (SFT_TRIGR & frame_pointer->type)
		{	/* We have encountered a trigger base frame. We cannot unroll it because there are C frames
			 * associated with it so we must interrupt this tp_restart and return to gtm_trigger() so
			 * it can unroll the base frame and rethrow the error to properly unroll the C stack.
			 */
			tprestart_rc = ERR_TPRETRY;
			tprestart_state = TPRESTART_STATE_MSTKUNW;
			DBGTRIGR((stderr, "tp_restart: Encountered trigger base frame in M-stack unwind - rethrowing\n"));
			INVOKE_RESTART;
		}
		/* If we unwound to a call-in base frame, and the outermost TSTART happened before the call-in base frame
		 * was created, we need to return to ydb_ci[p]() with the ERR_TPRETRY error code so this retry code
		 * can be bubbled up to the caller of the call-in.
		 */
		if ((SFT_CI & frame_pointer->type) && (tstart_gtmci_nested_level != TREF(gtmci_nested_level)))
		{
			mumps_status = ERR_TPRETRY;
			tprestart_state = TPRESTART_STATE_MSTKUNW;
			MUM_TSTART;
		}
		if (frame_pointer->type & SFT_CI) /*Call-ins first level frame from filters,and we have to still unwind*/
		{
			TREF(comm_filter_init) = FALSE;	/* Exiting from filter */
			op_unwind();			/* Unwind till the base level of CI */
			/* Below will return back to gtm_ci_exec, via the base frame.
			 * Since the base frame would be unwound it is ok to do so.
			 */
			frame_pointer->mpc = CODE_ADDRESS(gtm_levl_ret_code);
                	frame_pointer->ctxt = GTM_CONTEXT(gtm_levl_ret_code);
			mumps_status = ERR_TPRETRY;
                        tprestart_state = TPRESTART_STATE_MSTKUNW;
			MUM_TSTART; /* Trigger the base CI frame */
		}
		op_unwind();
	}
	/* From here on, no further rethrows of tp_restart() - the final finishing touches */
	assert((msp <= stackbase) && (msp > stacktop));
	assert((mv_chain <= (mv_stent *)stackbase) && (mv_chain > (mv_stent *)stacktop));
	assert(MVST_TPHOLD == tf->mvc->mv_st_type);
	/* Our stack frames are unwound to the correct frame but there could be mv_stents pushed on after we last (re)started
	 * this transaction. We need to get rid of them to get back to the correct restart state.
	 */
	for (mvc = mv_chain; mvc < tf->mvc;)
	{	/* Make sure we don't unwind the MVST_TPHOLD for our target level */
		assert((MVST_TPHOLD != mvc->mv_st_type) || ((newlevel - 1) != mvc->mv_st_cont.mvs_tp_holder.tphold_tlevel));
		DBGEHND((stderr, "tp_restart: unwinding mv_stent addr 0x"lvaddr" type %d\n", mvc, mvc->mv_st_type));
		unw_mv_ent(mvc);
		mvc = (mv_stent *)(mvc->mv_st_next + (char *)mvc);
	}
	assert((void *)mvc < (void *)frame_pointer);
	assert(mvc == tf->mvc);
	assert(mvc->mv_st_cont.mvs_tp_holder.tphold_tlevel == (dollar_tlevel - 1));
	DBGEHND((stderr, "tp_restart: Resetting msp from 0x"lvaddr" to 0x"lvaddr" (diff=%d)\n",
		 msp, mvc, INTCAST((unsigned char *)mvc - msp)));
	mv_chain = mvc;
	msp = (unsigned char *)mvc;
	/* Revert $ZTWormhole to its previous value */
	DBGTRIGR((stderr, "tp_restart: Restoring $ZTWORMHOLE and NULLifying $ZTSLATE (state %d)\n", tprestart_state));
	memcpy(&dollar_ztwormhole, &mvc->mv_st_cont.mvs_tp_holder.ztwormhole_save, SIZEOF(mval));
	if (1 == newlevel)
		memcpy(&dollar_ztslate, &literal_null, SIZEOF(mval));	/* Zap $ZTSLate at (re)start of lvl 1 transaction */
	assert(curr_symval == tf->sym);
	if (frame_pointer->flags & SFF_UNW_SYMVAL)
	{	/* A symval was popped in THIS stackframe by one of our last mv_stent unwinds which means
		 * l_symtab is fairly borked.
		 */
		assert(frame_pointer->l_symtab);	/* Would be NULL in replication processor */
		if (frame_pointer->flags & SFF_INDCE)
		{	/* An XECUTE or other indirect frame (see "comp_indr") whose symbol table the unwind discarded (see the
			 * SFF_UNW_SYMVAL check above) has its own l_symtab right below its temps, but as its rvector is that
			 * of its caller, "symbinit" may have given it a new one on the M stack, which the unwind could have
			 * released. Return to its own l_symtab and fill it from *this* symtab. It needs to be filled rather
			 * than just cleared as the restart resumes in the middle of the line, after the line has fetched its
			 * variables.
			 */
			frame_pointer->l_symtab = (ht_ent_mname **)(frame_pointer->temps_ptr
				- (frame_pointer->vartab_len * SIZEOF(ht_ent_mname *)));
			memset(frame_pointer->l_symtab, 0, frame_pointer->vartab_len * SIZEOF(ht_ent_mname *));
			frame_pointer->flags &= SFF_UNW_SYMVAL_OFF;
			gtm_fetch(0, 0);
		} else if ((unsigned char *)frame_pointer->l_symtab < msp)
		{	/* This condition is set up when a local routine is called which, since it is using the
			 * same code, uses the same l_symtab as the caller. But when an exclusive new is done in
			 * this frame, op_xnew creates a NEW symtab just for this frame. But when this code
			 * unwound back to the TSTART, we also unwound the l_symtab this frame was using. So here
			 * we verify this frame is a simple call frame from the previous and restore the use of its
			 * l_symtab if so. If not, assertpro. Note the outer SFF_UWN_SYMVAL check keeps  us from
			 * having non-existant l_symtab issues which is possible when we are MUPIP.
			 */
			if ((frame_pointer->rvector == frame_pointer->old_frame_pointer->rvector)
			    && (frame_pointer->vartab_ptr == frame_pointer->old_frame_pointer->vartab_ptr))
			{
				frame_pointer->l_symtab = frame_pointer->old_frame_pointer->l_symtab;
				frame_pointer->flags &= SFF_UNW_SYMVAL_OFF;	/* No need to clear symtab now */
			} else
				assertpro(FALSE);
		} else
		{	/* Otherwise the l_symtab needs to be cleared so its references get re-resolved to *this* symtab */
			memset(frame_pointer->l_symtab, 0, frame_pointer->vartab_len * SIZEOF(ht_ent_mname *));
			frame_pointer->flags &= SFF_UNW_SYMVAL_OFF;
		}
	}
	assert(tf == tp_pointer);
	assert(NULL == tf->old_tp_frame);
	dollar_truth = tf->dlr_t;
	dollar_zgbldir = tf->zgbldir;
	assert(0 != dollar_zgbldir.mvtype);
	GTMTRIG_ONLY(tprestart_state = TPRESTART_STATE_NORMAL);
	if (FALSE == tf->restartable)
	{	/* Transation is not restartable. Be sure to leave things in a state that the transaction could
		 * be continued if an error handler has a mind to do that.
		 */
		GTMTRIG_ONLY(DBGTRIGR((stderr, "tp_restart: Leaving tp_restart via TRESTNOT error - state reset to 0\n")));
		if (save_jnlpool != jnlpool)
			jnlpool = save_jnlpool;
		/* A transaction that is not restartable never restarts, so $TRESTART stays 0, and so must this count of
		 * restarts that $TRESTART does not reflect, even though "t_tries" was incremented above.
		 */
		assert(0 == dollar_trestart);
		DEBUG_ONLY(TREF(tp_restart_dont_counts) = 0);
		if (IS_MCODE_RUNNING)
		{
			getzposition(&beganHere);
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_TRESTNOT);		/* Separate msgs so we get both */
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_TRESTLOC, 4, beganHere.str.len, beganHere.str.addr,
				(TREF(tp_restart_entryref)).str.len, (TREF(tp_restart_entryref)).str.addr);
			RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(8) ERR_TRESTNOT, 0, ERR_TRESTLOC, 4,
				beganHere.str.len, beganHere.str.addr,
				(TREF(tp_restart_entryref)).str.len, (TREF(tp_restart_entryref)).str.addr);
		} else
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_TRESTNOT);
		return 0; /* for the compiler only -- never executed */
	}
	++dollar_trestart;
#	ifdef DEBUG
	if (0 > TREF(tp_restart_dont_counts))	/* negative is a flag from TPNOTACID - do increment here */
	{
		TREF(tp_restart_dont_counts) = -TREF(tp_restart_dont_counts);
		(TREF(tp_restart_dont_counts))++;
	}
	assert(0 <= TREF(tp_restart_dont_counts));	/* NOTE: should tp_restart_dont_counts wrap, asserts will fail */
	assert(dollar_trestart >= TREF(tp_restart_dont_counts));
	assert(MAX_TRESTARTS > (dollar_trestart - TREF(tp_restart_dont_counts))); /* a magic number limit for restarts */
#	endif
	if (!dollar_trestart)		/* in case of a wrap */
		dollar_trestart--;
	/* Now that we are done with all the cleanup related to this restart, issue rts_error if we are update process.
	 * updproc_ch knows to handle this SIGNAL.
	 */
	assert(cdb_sc_normal != status);
	if (is_updproc && ((cdb_sc_onln_rlbk1 == status) || (cdb_sc_onln_rlbk2 == status)))
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_REPLONLNRLBK);
	if (handle_errors_internally)
		REVERT;
	TREF(expand_prev_key) = FALSE; /* in case we did a "t_retry" in the middle of "gvcst_zprevious2" or "gvcst_reversequery2" */
	GTMTRIG_ONLY(DBGTRIGR((stderr, "tp_restart: completed\n")));
	if (save_jnlpool != jnlpool)
		jnlpool = save_jnlpool;
	return 0;
}
