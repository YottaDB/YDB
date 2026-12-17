/****************************************************************
 *								*
 * Copyright (c) 2001-2022 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2018-2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include "gtm_stdio.h"

#include "gdsroot.h"
#include "gdsbgtr.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "filestruct.h"
#include "jnl.h"
#include "send_msg.h"
#include "caller_id.h"
#include "sleep_cnt.h"
#include "is_proc_alive.h"
#include "interlock.h"
#include "add_inter.h"
#include "wcs_backoff.h"
#include "wcs_get_space.h"
#include "wcs_sleep.h"
#include "wcs_flu.h"
#include "wcs_wt.h"
#include "gtm_time.h"
#include "gtm_string.h"
#include "cli.h"
#include "util.h"
#include "wbox_test_init.h"
#include "have_crit.h"
#include "anticipatory_freeze.h"
#include "gtmio.h"
#include "region_freeze_multiproc.h"
#include "memcoherency.h"

#ifdef DEBUG_FREEZE
GBLREF	boolean_t	caller_id_flag;
#endif
GBLREF  volatile int4	db_fsync_in_prog;
GBLREF	bool		in_mupip_freeze;
GBLREF	uint4		process_id;
GBLREF	boolean_t	debug_mupip;
GBLREF	jnl_gbls_t	jgbl;
GBLREF	gd_region	*gv_cur_region;

STATICDEF	int4			rf_epoch_interval_sav;
STATICDEF	sgmnt_data_ptr_t	rf_csd_sav;

# define FREEZE_ID	((0 == user_id) ? FROZEN_BY_ROOT : user_id)
# define FREEZE_MATCH	process_id
# define OWNERSHIP	(in_mupip_freeze ? (csd->freeze == freeze_id) : (csd->image_count == FREEZE_MATCH))
# define NEG_STR(VAL)	((VAL) ? "" : "NO")

#ifdef DEBUG_FREEZE
#define SEND_FREEZEID(STATE, CSA)							\
{											\
	caller_id_flag = FALSE;								\
	send_msg_csa(CSA_ARG(CSA) VARLSTCNT(9) ERR_FREEZEID, 7, LEN_AND_STR(STATE),	\
			DB_LEN_STR(region),						\
			freeze_id, FREEZE_MATCH, caller_id(0));				\
	caller_id_flag = TRUE;								\
}

error_def(ERR_FREEZEID);
#endif

error_def(ERR_DBFREEZEON);
error_def(ERR_DBFREEZEOFF);

CONDITION_HANDLER(region_freeze_jnl_switch_ch);

freeze_status	region_freeze(gd_region *region, boolean_t freeze, boolean_t override, boolean_t wait_for_kip,
				uint4 online, boolean_t flush_sync)
{
	freeze_status		rval;

	rval = region_freeze_main(region, freeze, override, wait_for_kip, online, flush_sync, NULL);

	if (REG_FREEZE_SUCCESS == rval)
		rval = region_freeze_post(region);

	return rval;
}

freeze_status	region_freeze_main(gd_region *region, boolean_t freeze, boolean_t override, boolean_t wait_for_kip,
					uint4 online, boolean_t flush_sync, freeze_reg_mp_state *pfrms)
{
	uint4			freeze_id, sleep_counter;
	sgmnt_addrs		*csa;
	sgmnt_data_ptr_t	csd;
	node_local_ptr_t	cnl;
	jnl_private_control	*jpc;
	unix_db_info    	*udi;
	uint4			standalone;
	uint4			jnl_status;
	int			dummy_errno, save_errno;
	uint4			was_online;
	char			time_str[CTIME_BEFORE_NL + 2];       /* for GET_CUR_TIME macro */
	boolean_t		cleanup_autorelease, jnl_switch_done, kip_alive, was_crit, jnl_switch_err;
	freeze_status		rval;
	unsigned int		lcnt;

	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	freeze_id = FREEZE_ID;
	csa = &FILE_INFO(region)->s_addrs;
	csd = csa->hdr;
	cnl = csa->nl;
	udi = FILE_INFO(region);
	standalone = udi->grabbed_access_sem;
	was_crit = csa->now_crit;
	if (freeze)
	{
		if (!was_crit)
		{
			if (online && !standalone)
			{	/* Flush db without crit so we have less work to do while holding crit. */
				SET_GBL_JREC_TIME;
				JNL_ENSURE_OPEN_WCS_WTSTART(csa, region, csd->n_bts, NULL, FALSE, dummy_errno);
			}
			if (pfrms)
			{	/* Grab crit in parallel is not safe.
				 * We need to grab crit in a specific order to avoid deadlocks.
				 */
				while (pfrms->region_index > pfrms->pfms->grab_crit_counter)
				{	/* Keep pre-flushing while waiting to grab crit in a specific order, to make
					 * parallel FREEZE -ONLINE less disruptive.
					 */
					JNL_ENSURE_OPEN_WCS_WTSTART(csa, region, csd->n_bts, NULL, FALSE, dummy_errno);
				}
			}
			grab_crit(region, WS_79);
		}
		INCR_INHIBIT_KILLS(cnl);
		if (OWNERSHIP)
		{
			DECR_INHIBIT_KILLS(cnl);
			if (!was_crit)
			{
				if (pfrms)
				{
					INCR_CNT(&pfrms->pfms->grab_crit_counter, &pfrms->pfms->grab_crit_latch);
					INCR_REG_FROZEN_COUNT(pfrms->pfms, FALSE);
				}
				rel_crit(region);
			}
			return REG_FREEZE_SUCCESS;
		}
		if (!override && csd->freeze)
		{
			DECR_INHIBIT_KILLS(cnl);
			if (!was_crit)
			{
				if (pfrms)
				{
					INCR_CNT(&pfrms->pfms->grab_crit_counter, &pfrms->pfms->grab_crit_latch);
					INCR_REG_FROZEN_COUNT(pfrms->pfms, FALSE);
				}
				rel_crit(region);
			}
			return REG_ALREADY_FROZEN;
		}
		/* If override is TRUE we don't need to wait for KIP to become zero */
		sleep_counter = 1;
		if (!override && wait_for_kip && (0 < csd->kill_in_prog))
		{
			if (!was_crit)
				rel_crit(region);
			/* MUPIP FREEZE/INTEG and BACKUP's DBG qualifier prints extra debug messages while waiting for KIP */
			if (debug_mupip)
			{
				GET_CUR_TIME(time_str);
				util_out_print("!/MUPIP INFO: !AD : Start kill-in-prog wait for database !AD", TRUE,
					       CTIME_BEFORE_NL, time_str, DB_LEN_STR(region));
			}
			do
			{
				/* Note: We don't hold crit here so one might wonder if "csd->kill_in_prog" can become
				 * non-zero after we find it to be zero below. One might think that is not possible
				 * because we have already inhibited the start of new kills (INCR_INHIBIT_KILLS call
				 * above). But that is not true. A KILL that is in its final retry (i.e. "t_tries" is
				 * CDB_STAGNATE) goes ahead with the kill in spite of "cnl->inhibit_kills" being
				 * non-zero (see "cdb_sc_inhibitkills" usages in "t_end.c" and "tp_tend.c") and so
				 * can do an INCR_KIP after we find "csd->kill_in_prog" to be zero. Since that INCR_KIP
				 * happens while holding crit, we grab crit and recheck "csd->kill_in_prog" below and
				 * go back to waiting in case it is non-zero. Note that "mupip_backup.c" does a similar
				 * recheck of "cs_data->kill_in_prog" after grabbing crit for the same reason.
				 */
				if (!csd->kill_in_prog)
				{
					if (was_crit)
						break;
					grab_crit(region, WS_80);
					if (!csd->kill_in_prog)
						break;	/* Found it to be zero while holding crit. Safe to proceed. */
					rel_crit(region);	/* A final-retry KILL slipped in. Wait some more. */
				}
#				ifdef DEBUG
				if (WBTEST_ENABLED(WBTEST_FREEZE_KIP_SCAN_AFTER_KILL_ENDS) && !was_crit)
				{	/* Let the KILL counted in the "kill_in_prog" read above end before "KIP_PIDS_ALIVE" below
					 * looks in "kip_pid_array" for a live process doing a KILL
					 */
					int	wait_counter;

					util_out_print("INFO : WBTEST_FREEZE_KIP_SCAN_AFTER_KILL_ENDS waiting for the KILL to end",
						TRUE);
					for (wait_counter = 0; wait_counter < 300; wait_counter++)	/* at most 5 minutes */
					{
						KIP_PIDS_ALIVE(csa, kip_alive);
						if (!kip_alive && !csd->kill_in_prog)
							break;
						LONG_SLEEP(1);
					}
				}
#				endif
				KIP_PIDS_ALIVE(csa, kip_alive);
				if (!kip_alive)
				{	/* "KIP_PIDS_ALIVE" looks in "kip_pid_array" for a live process doing a KILL, and found
					 * none. "kill_in_prog" was read above, before "KIP_PIDS_ALIVE" ran, and a KILL that ends
					 * in between lowers "kill_in_prog" before it removes its pid (see "DECR_KIP"). So finding
					 * no live process does not show that the KILL counted in "kill_in_prog" has no process
					 * left. Run "KIP_PIDS_ALIVE" again holding crit, where no KILL can add itself
					 * ("INCR_KIP" runs holding crit), and only then read "kill_in_prog" again. A pid that
					 * this second "KIP_PIDS_ALIVE" misses was removed after its count was lowered, so a
					 * non-zero "kill_in_prog" now belongs to no live process (for example, a process
					 * killed by kill -9 during its KILL: it runs no exit handling, so "secshr_db_clnup()"
					 * does not move its count from "kill_in_prog" to "abandoned_kills").
					 */
					if (!was_crit)
						grab_crit(region, WS_80);
					KIP_PIDS_ALIVE(csa, kip_alive);
					SHM_READ_MEMORY_BARRIER;
					if (!csd->kill_in_prog)
						break;	/* The KILL finished. Proceed holding crit as the break above does. */
					if (!kip_alive)
					{	/* No process is left that could clear "kill_in_prog". Leave the counter where
						 * a timeout would have left it, as the state to hand the code below is that
						 * same state: a wait that is over with "kill_in_prog" still set, which is what
						 * returns REG_HAS_KIP.
						 */
						sleep_counter = MAX_CRIT_TRY;
						break;
					}
					if (!was_crit)
						rel_crit(region);	/* A final-retry KILL slipped in. Wait some more. */
				}
				wcs_sleep(sleep_counter);
			} while (MAX_CRIT_TRY > sleep_counter++);
			if (debug_mupip)
			{
				GET_CUR_TIME(time_str);
				util_out_print("!/MUPIP INFO: !AD : Done with kill-in-prog wait on region", TRUE,
					       CTIME_BEFORE_NL, time_str);
			}
			TREF(kip_wait_done) = TRUE;	/* "mu_int_maps" does not wait for this region a second time */
			if (!csa->now_crit)
			{	/* We get here without crit only if the above do/while loop timed out (in which case
				 * the "MAX_CRIT_TRY <= sleep_counter" check below returns REG_HAS_KIP). Grab crit like
				 * the rest of the code below expects.
				 */
				assert(!was_crit && (MAX_CRIT_TRY <= sleep_counter));
				grab_crit(region, WS_80);
			}
		}
		if (pfrms)
		{	/* Increment counter and grab the next crit */
			INCR_CNT(&pfrms->pfms->grab_crit_counter, &pfrms->pfms->grab_crit_latch);
		}
		/* if can't ever be true when override is true. */
		if (MAX_CRIT_TRY <= sleep_counter)
		{
			DECR_INHIBIT_KILLS(cnl);
			if (!was_crit)
			{
				if (pfrms)
					INCR_REG_FROZEN_COUNT(pfrms->pfms, FALSE);
				rel_crit(region);
			}
			return REG_HAS_KIP;
		}
		if (online && !was_crit && !standalone)
		{	/* Flush any remaining writes with crit/without latch so any wcs_flu() below doesn't have to,
			 * so we can keep the time the latch is held to a minimum.
			 */
			JNL_ENSURE_OPEN_WCS_WTSTART(csa, region, csd->n_bts, NULL, FALSE, dummy_errno);
		}
		/* Return value of "grab_latch" does not need to be checked because we pass GRAB_LATCH_INDEFINITE_WAIT as timeout */
		grab_latch(&cnl->freeze_latch, GRAB_LATCH_INDEFINITE_WAIT, WS_81, csa);
		rval = REG_FREEZE_SUCCESS;
		jnl_switch_done = FALSE;
		jpc = csa->jnl;
		if (online && JNL_ENABLED(csd) && !standalone)
		{	/* We can't switch journal files while frozen, so switch up front to allow as many updates as possible
			 * while frozen.
			 */
			/* Before writing to jnlfile, adjust jgbl.gbl_jrec_time if needed to maintain time order of jnl
			 * records. This needs to be done BEFORE the jnl_ensure_open.
			 */
			ADJUST_GBL_JREC_TIME(jgbl, jpc->jnl_buff);
			jnl_status = jnl_ensure_open(region, csa);
			if (0 == jnl_status)
			{	/* An online freeze can cause a long delay between epochs, but mur_tp_resolve_time()
				 * assumes that we have epochs every jfh->epoch_interval, allowing MAX_EPOCH_DELAY for
				 * wiggle room. It also assumes that this interval relates reasonably to the maximum
				 * journal record time, so we can't just set an arbitrarily large value. Since we just
				 * set the jgbl_rec_time above, and it should be large enough, we can use that, until
				 * it eventually gets too large, at which time we can base it on INT_MAX.
				 * Setting the cs_data->epoch_interval before the journal file switch causes it to
				 * be copied to jfh->epoch_interval, and we restore it below. The restored value will
				 * then appear in the next journal file to which we will switch on the unfreeze.
				 */
				rf_epoch_interval_sav = csd->epoch_interval;
				rf_csd_sav = csd;
				ESTABLISH_NORET(region_freeze_jnl_switch_ch, jnl_switch_err);
				assert(!jnl_switch_err);
				csd->epoch_interval = MIN(jgbl.gbl_jrec_time, INT_MAX) - MAX_EPOCH_DELAY;
				jnl_switch_done = TRUE;
				if (EXIT_ERR == SWITCH_JNL_FILE(jpc))
					rval = REG_JNL_SWITCH_ERROR;
				csd->epoch_interval = rf_epoch_interval_sav;
				REVERT;
			} else
				rval = REG_JNL_OPEN_ERROR;
		}
		if (REG_FREEZE_SUCCESS != rval)
		{
			DECR_INHIBIT_KILLS(cnl);
			if (!was_crit)
			{
				if (pfrms)
					INCR_REG_FROZEN_COUNT(pfrms->pfms, FALSE);
				rel_crit(region);
			}
			rel_latch(&cnl->freeze_latch);
			return rval;
		}
		SIGNAL_WRITERS_TO_STOP(cnl);
		WAIT_FOR_WRITERS_TO_STOP(cnl, lcnt, MAXWTSTARTWAIT);
		csd->freeze = freeze_id;		/* the order of this line and the next is important */
		csd->image_count = FREEZE_MATCH;
		csa->freeze = TRUE;
		cnl->freeze_online = online;
		DEBUG_ONLY(cnl->freezer_waited_for_kip = wait_for_kip;)
		SIGNAL_WRITERS_TO_RESUME(cnl);
		DECR_INHIBIT_KILLS(cnl);
		if (flush_sync)
		{
			if (!wcs_flu(WCSFLU_FLUSH_HDR | WCSFLU_WRITE_EPOCH))
				rval = REG_FLUSH_ERROR;
			assert((freeze_id == csd->freeze) && (FREEZE_MATCH == csd->image_count));
		}
		if (!was_crit)
		{
			if (pfrms)
			{	/* Wait for all regions to grab crit before releasing it on ours.
				 * This ensures that we had a point where all regions were stopped before restarting with ONLINE.
				 */
				INCR_REG_FROZEN_COUNT(pfrms->pfms, TRUE);
				if (csd->asyncio)
					wcs_wtfini(region, CHECK_IS_PROC_ALIVE_FALSE, NULL);
			}
			rel_crit(region);
		}
		if (flush_sync)
		{
			assert(!csa->now_crit);
			DO_JNL_FSYNC_OUT_OF_CRIT_IF_NEEDED(region, csa, jpc, jpc->jnl_buff); /* Do WCSFLU_SYNC_EPOCH out of crit */
			DB_FSYNC(region, udi, csa, db_fsync_in_prog, save_errno);
		}
#		ifdef DEBUG_FREEZE
		SEND_FREEZEID("FREEZE", csa);
#		endif
		rel_latch(&cnl->freeze_latch);
		/* Note, this comment and the next 2 lines after this comment are checked in the test r204/generated_from_msg-ydb858.
		 * If modified, you need to make the same change in the outref file.
		 */
		send_msg_csa(CSA_ARG(csa) VARLSTCNT(7) ERR_DBFREEZEON, 5, DB_LEN_STR(region), NEG_STR(override), NEG_STR(online),
								NEG_STR(online & CHILLED_AUTORELEASE_MASK));
		return rval;
	}
	/* !freeze */
	/* Return value of "grab_latch" does not need to be checked because we pass GRAB_LATCH_INDEFINITE_WAIT as timeout */
	grab_latch(&cnl->freeze_latch, GRAB_LATCH_INDEFINITE_WAIT, WS_82, csa);
	/* If there is no freeze, but there is a freeze_online, then there was an autorelease, which needs to be cleaned up
	 * by the normal unfreeze procedure. However, we only do it in MUPIP FREEZE -OFF to ensure that the user gets a warning.
	 */
	cleanup_autorelease = ((0 == csd->freeze) && CHILLED_AUTORELEASE(csa) && in_mupip_freeze);
	if ((0 == csd->freeze) && !cleanup_autorelease)
	{
		rel_latch(&cnl->freeze_latch);
		return REG_FREEZE_SUCCESS;
	}
	if (override || OWNERSHIP || cleanup_autorelease)
	{
		was_online = cnl->freeze_online;
		csd->image_count = 0;		/* the order of this line and the next is important */
		csd->freeze = 0;
		/* The order of the "csd->freeze" store above and the "cnl->freeze_online" store below matters to concurrent
		 * users of the FROZEN_HARD macro, which computes "csd->freeze && !cnl->freeze_online". Note that we hold only
		 * the freeze latch here (not crit) so those users can and do run concurrently with us. If they were to observe
		 * the "cnl->freeze_online" store below without also observing the "csd->freeze" store above, FROZEN_HARD would
		 * incorrectly report a hard freeze on a database that is being unfrozen. On a weak memory model (e.g. aarch64)
		 * the two plain stores can be observed by another processor in either order, so a memory barrier is needed to
		 * guarantee that ordering. It pairs with the SHM_READ_MEMORY_BARRIER in the DBG_SET_FROZEN_HARD_CONFIRMED macro.
		 */
		SHM_WRITE_MEMORY_BARRIER;
		cnl->freeze_online = FALSE;
		csa->freeze = FALSE;
		rel_latch(&cnl->freeze_latch);
#		ifdef DEBUG_FREEZE
		SEND_FREEZEID("UNFREEZE", csa);
#		endif
		rval = REG_FREEZE_SUCCESS;
		if (was_online && !standalone)
		{
			csa->needs_post_freeze_online_clean = TRUE;
		}
		if (flush_sync && !(was_online && JNL_ENABLED(csd)))
		{
			csa->needs_post_freeze_flushsync = TRUE;
		}
		/* Note, this comment and the next 2 lines after this comment are checked in the test r204/generated_from_msg-ydb858.
		 * If modified, you need to make the same change in the outref file.
		 */
		send_msg_csa(CSA_ARG(csa) VARLSTCNT(6) ERR_DBFREEZEOFF, 4, DB_LEN_STR(region), NEG_STR(override),
								NEG_STR(cleanup_autorelease));
		return rval;
	} else
		rel_latch(&cnl->freeze_latch);
	return REG_ALREADY_FROZEN;
}

freeze_status region_freeze_post(gd_region *region)
{
	sgmnt_addrs		*csa;
	sgmnt_data_ptr_t	csd;
	jnl_private_control	*jpc;
	uint4			jnl_status;
	int			dummy_errno;
	boolean_t		was_crit;
	freeze_status		rval;
	int			slp_cnt;
	boolean_t		is_logged = FALSE;

	csa = &FILE_INFO(region)->s_addrs;
	csd = csa->hdr;
	was_crit = csa->now_crit;
	rval = REG_FREEZE_SUCCESS;
	if (csa->needs_post_freeze_online_clean)
	{
		SET_GBL_JREC_TIME;
		if (!was_crit)
		{	/* Flush db without crit before journal file switch/epoch which require crit. */
			JNL_ENSURE_OPEN_WCS_WTSTART(csa, region, csd->n_bts, NULL, FALSE, dummy_errno);
		}
		if (JNL_ENABLED(csd))
		{	/* Do an extra journal file switch to undo the epoch_interval override above. */
			jpc = csa->jnl;
			if (!was_crit)
				grab_crit(region, WS_83);
			/* If another freeze managed to sneak in after we dropped the latch, skip the switch. */
			if (!FROZEN(csd))
			{
				ADJUST_GBL_JREC_TIME(jgbl, jpc->jnl_buff);
				jnl_status = jnl_ensure_open(region, csa);
				if (0 == jnl_status)
				{
					if (EXIT_ERR == SWITCH_JNL_FILE(jpc))
						rval = REG_JNL_SWITCH_ERROR;
				} else
					rval = REG_JNL_OPEN_ERROR;
			}
			if (!was_crit)
				rel_crit(region);
		}
		csa->needs_post_freeze_online_clean = FALSE;
	}
	slp_cnt = 0;
	if (csa->needs_post_freeze_flushsync)
	{
		/* we can't wcs_flu() until donotflush_dbjnl != TRUE because another process
		 * like online rollback might be fooling with things, previously this
		 * was not checked, and wcs_flu() would assert out on donotflush_dbjnl.
		 * The assert below warns us in dbg something is iffy, if we are in pro
		 * and we still don't see FALSE on donotflush_dbjnl,
		 * we call wcs_flu() regardless, which the previous code did too.*/
		while (TRUE == csa->nl->donotflush_dbjnl)
		{
			assert(1000 > slp_cnt);
			if (1000 <= slp_cnt)
				break;
			if (!(slp_cnt % 100))
				is_logged = FALSE;
			if (!is_logged)
			{
				send_msg_csa(CSA_ARG(csa) VARLSTCNT(4) ERR_TEXT, 2,
					LEN_AND_LIT("Freeze spinning for clean DB header"));
				is_logged = TRUE;
			}
			wcs_sleep(++slp_cnt); /* wcs_sleep maxes out at 10ms so this loop should run in ~ 10sec worst case */
		}
		if (!wcs_flu(WCSFLU_FLUSH_HDR | WCSFLU_WRITE_EPOCH | WCSFLU_SYNC_EPOCH))
			rval = REG_FLUSH_ERROR;
		csa->needs_post_freeze_flushsync = FALSE;
	}
	return rval;
}

CONDITION_HANDLER(region_freeze_jnl_switch_ch)
{
	START_CH(TRUE);
	rf_csd_sav->epoch_interval = rf_epoch_interval_sav;
	NEXTCH;
}
