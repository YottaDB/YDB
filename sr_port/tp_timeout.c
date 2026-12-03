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

/* ------------------------------------------------------------------
 * 	Routines & data for managing TP timeouts
 * ------------------------------------------------------------------
 */

#include "mdef.h"

#include "gtm_stdio.h"

/* tp_timeout.h needs to be included to potentially define DEBUG_TPTIMEOUT_DEFERRAL */
#include "tp_timeout.h"
#ifdef DEBUG_TPTIMEOUT_DEFERRAL
#  include "gtm_time.h"
#endif
#include "gdsroot.h"
#include "gt_timer.h"
#include "xfer_enum.h"
#include "have_crit.h"
#include "deferred_events.h"
#include "deferred_events_queue.h"
#include "op.h"
#include "fix_xfer_entry.h"
#include "error_trap.h"
#include "gtm_time.h"
#include "io.h"
#include "gtmio.h"
#include "anticipatory_freeze.h"
#include "tpnotacid_chk_inline.h"

#define TP_TIMER_ID (TID)&tp_start_timer	/* TODO: move to tp_timeout.h */
#define TP_QUEUE_ID &tptimeout_set

/* External variables */
GBLREF boolean_t			in_timed_tn, tp_timeout_set_xfer, ztrap_explicit_null;
GBLREF dollar_ecode_type		dollar_ecode;
GBLREF int				process_exiting;
GBLREF intrpt_state_t			intrpt_ok_state;
GBLREF jnlpool_addrs_ptr_t		jnlpool;
GBLREF mval				dollar_zdir;
GBLREF stack_frame			*frame_pointer;
GBLREF uint4				dollar_tlevel, dollar_trestart;
GBLREF unsigned int			t_tries;
GBLREF volatile  boolean_t		dollar_zininterrupt;
GBLREF volatile int4			outofband;
GBLREF xfer_entry_t     		xfer_table[];

LITREF mval	literal_mv_bias;

error_def(ERR_TPTIMEOUT);

/* =============================================================================
 * FILE-SCOPE FUNCTIONS
 * =============================================================================
 */
/* ------------------------------------------------------------------
 * Timer handler (Set -> Expired)
 * - Should only happen if a timeout has been started (and not cancelled), and has not yet expired.
  * - May be called by op_fnfgncal in case of signal disruption of TP
  * ------------------------------------------------------------------
 */
void tp_expire_now(TID tid, int4 len, void *data)
{
	boolean_t		letitbe = FALSE;
	jnlpool_ctl_ptr_t	jctl;
	mstr			tspos_pos, tstrt_pos;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	SHOWTIME(asccurtime);
	DBGDFRDEVNT((stderr, "%d %s: tp_expire_now: %s Driving xfer_set_handlers\n", __LINE__, __FILE__, asccurtime));
	assert(in_timed_tn);
	jctl = (NULL != jnlpool) ? jnlpool->jnlpool_ctl : NULL;
	if (!dollar_tlevel)							/* must be in a TP to matter */
		return;
	if ((TREF(tptime_intervals_left) && !(letitbe = 			/* time remaining; WARNING: assignment */
		((frame_pointer->type & SFT_DM)					/* direct mode implies debugging */
		|| IS_REPL_INST_FROZEN(TREF(defer_instance_freeze))		/* or frozen instance */
		|| ((NULL != jctl) && jctl->onln_rlbk_pid)))))			/* or repl jrnl pool and active online rollback */
	{	/* if there is more time and no reason to hold off deliver a warning unless the last interval just ended */
		if (--(TREF(tptime_intervals_left)))
		{
			GET_MASTER_TSTART(&tstrt_pos);
			GET_TS_POSITION(&tspos_pos);
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_TPTIMEOUT, 10, dollar_trestart,
				TREF(tptimeout_intervals) - TREF(tptime_intervals_left), TREF(tptimeout_intervals),
				TREF(dollar_zmaxtptime), RTS_ERROR_LITERAL("-"), RTS_ERROR_MSTR(&tstrt_pos),
				RTS_ERROR_MSTR(&tspos_pos));
		}
	}
	if (letitbe || TREF(tptime_intervals_left))
	{	/* tptime_intervals still left or_holding off */
		start_timer(TP_TIMER_ID, TREF(dollar_zmaxtptime) / TREF(tptimeout_intervals), &tp_expire_now, 0, NULL);
		assert(0 < TREF(tptime_intervals_left));
		DBGDFRDEVNT((stderr, "%d %s: let it be: %s; left: %d if stagnate %d log\n", __LINE__, __FILE__, asccurtime,
			TREF(tptime_intervals_left), dollar_trestart));
		return;
	}
	DBGDFRDEVNT((stderr, "%d %s: tp_expire_now: tp_timeout_set_xfer: %d\n", __LINE__, __FILE__, tp_timeout_set_xfer));
	TP_TIMEOUT_SET_XFER;
}

/* ------------------------------------------------------------------
 * Set transfer table for synchronous handling of TP timeout.
 * Should be called only from set_xfer_handlers.
 * Notes:
 *  - Dummy parameter is for calling compatibility.
 */
void tptimeout_set(int4 dummy_param)
{
	intrpt_state_t	prev_intrpt_state;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(INTRPT_IN_EVENT_HANDLING == intrpt_ok_state);
	assert(tptimeout == outofband);
	if (dollar_zininterrupt || ((0 < dollar_ecode.index) && ETRAP_IN_EFFECT))
	{	/* Error handling or job interrupt is in effect - defer tp timeout until $ECODE is cleared and/or we have unrolled
		* the job interrupt frame.
		*/
		if (tptimeout == outofband)
			outofband = no_event;
		else
			assert(FALSE || outofband);
		TAREF1(save_xfer_root, tptimeout).event_state = queued;
		SAVE_XFER_QUEUE_ENTRY(tptimeout, 0);
		SHOWTIME(asccurtime);
		DBGDFRDEVNT((stderr, "%d %s %s: tptimeout_set - pending entries for tptimout\n", __LINE__, __FILE__,
			asccurtime));
		return;
	}
	DBGDFRDEVNT((stderr, "%d %s %s: tptimeout_set: TP timeout *NOT* deferred - zinint: %d, ecindex: %d,  et: %d\n",
		__LINE__, __FILE__,asccurtime, dollar_zininterrupt, dollar_ecode.index, ETRAP_IN_EFFECT));
	if (queued == (TAREF1(save_xfer_root, tptimeout)).event_state)
		REMOVE_XFER_QUEUE_ENTRY(tptimeout);
	TAREF1(save_xfer_root, tptimeout).event_state = pending;
	outofband = tptimeout;
	DEFER_INTO_XFER_TAB;
	tp_timeout_set_xfer = TRUE;
	DBGDFRDEVNT((stderr, "%d %s: tptimeout_set - tptimeout outofband now pending\n", __LINE__, __FILE__));
	assert((pending == TAREF1(save_xfer_root, tptimeout).event_state)
		|| ((active == TAREF1(save_xfer_root, tptimeout).event_state)));
}

/* ------------------------------------------------------------------
 * Start timer
 * Note: timer handler data length and pointer are specified as 0 and null, respectively.
 * Handler parameter list should therefore probably be (... int4, char*), due to
 * how it's called from timer_handler(), but other invokers use 0 and null.
 * ------------------------------------------------------------------
 */
void tp_start_timer(int4 timeout_milliseconds)
{
	SHOWTIME(asccurtime);
	DBGDFRDEVNT((stderr, "%d %s %s: tp_start_timer - tptimeout: %d\n", __LINE__, __FILE__, asccurtime, timeout_milliseconds));
	in_timed_tn = TRUE;
	start_timer(TP_TIMER_ID, timeout_milliseconds, &tp_expire_now, 0, NULL);
}

/* ------------------------------------------------------------------
 * Transaction done, clear pending timeout:
* - Ok to call even if no timeout was set.
 * - Reset transfer table if expired and timeout was the reason.
 * - Resets expired flag AFTER cancelling the timer,
 *   in case the alarm expires just before it's cancelled.
 * Notes:
 * - Test for tp_timeout_set_xfer may obsolete use of conditional
 *   xfer_table reset function. If so, should change this routine
 *   to simply return value of tp_timeout_set_xfer when entered.
 * ------------------------------------------------------------------
 */
void tp_clear_timeout(boolean_t clear_in_timed_tn)
{
	boolean_t	already_ev_handling;
	intrpt_state_t	prev_intrpt_state;
	save_xfer_entry	*entry;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	SHOWTIME(asccurtime);
	/* WARNING! AIO sets multi_thread_in_use which disables DEFER_INTERRUPTS, treat it like an active event */
	if (!(already_ev_handling = ((INTRPT_IN_EVENT_HANDLING == intrpt_ok_state) || multi_thread_in_use)))
		DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);
	DBGDFRDEVNT((stderr, "%d %s %s: tp_clear_timeout - clearing tptimeout while %sin timed tn\n", __LINE__, __FILE__,
		asccurtime, in_timed_tn ? "": "not "));
	if (in_timed_tn)
	{
		/* ------------------------------------------------
		 * Works whether or not timer already expired.
		 * ------------------------------------------------
		 */
		DBGDFRDEVNT((stderr, "%d %s: tptimeout_clear_timer - queued: %d\n", __LINE__, __FILE__,
			     TAREF1(save_xfer_root, tptimeout).event_state));
		cancel_timer(TP_TIMER_ID);
		(TREF(tp_deadline)).at_usec = 0;
		(TREF(tp_deadline)).at_sec = 0;
		entry = &TAREF1(save_xfer_root, tptimeout);
		if (queued == entry->event_state)
			REMOVE_XFER_QUEUE_ENTRY(tptimeout);
#		ifdef DEBUG
		if (pending == entry->event_state)
		{
			if (gtm_white_box_test_case_enabled && (WBTEST_ZTIM_EDGE == gtm_white_box_test_case_number))
				DBGFPF((stderr, "%d %s: tp_clear_timeout - resetting the xfer entries for tptimeout\n",
					__LINE__, __FILE__));
		}
#		endif
		/* For unambiguous state, clear this flag after cancelling timer and before clearing expired flag */
		if (clear_in_timed_tn)	/* Reset in_timed_tn, unless directed not to. Only start sets to TRUE */
			in_timed_tn = FALSE;
		DBGDFRDEVNT((stderr, "%d %s: tptimeout_clear_timer - clearing in_timed_tn: %d\n",
			     __LINE__, __FILE__, entry->event_state));
		/* -----------------------------------------------------
		 * Should clear xfer settings only if set them.
		 * -----------------------------------------------------
		 */
		if (tp_timeout_set_xfer)
		{	/* ------------------------------------------------
			 * Get here only:
			 * - if set xfer_table due to timer pop.
			 * - if timeout is aborting transaction, or
			 * - if committing and timer popped too late to stop it => want to undo xfer_table change
			 * --------------------------------------------
			 */
			entry->event_state = active;
			(void)xfer_reset_if_setter(tptimeout);
			SHOWTIME(asccurtime);
			DBGDFRDEVNT((stderr, "%d %s %s: tp_clear_timeout - timer already popped - clearing driver indicator\n",
				__LINE__, __FILE__, asccurtime));
			tp_timeout_set_xfer = FALSE;
		} else
		{	/* ----------------------------------------------------
			 * Get here only if clearing TP timer when a
			 * TP timeout did not set xfer_table.
			 * Examples:
			 *   -- Before timer popped, via op_tcommit, if successfully committing a timed transaction.
			 *      NOTE: other events could be pending, if they occurred late in transaction.
			 *   -- After timer popped, also via op_tcommit, if successfully committing a timed transaction
			 *       and another event occurred first (but too late in transaction to abort it).
			 *   -- Before or after timer popped, if another event (e.g. ^C) happened first,
			 *       and now that event is clearing TP timer to prevent timer pop in M handler before it can TROLLBACK
			 *       via op_trollback(), whether in user code or otherwise (e.g. at exit).		BYPASSOK
			 * ----------------------------------------------------
			 * (There's nothing to do) */
		}
		entry->event_state = not_in_play;
	}
	if (!already_ev_handling)
		ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
}

void tp_timeout_action(void)
{	/* driven at tp timeout recognition point by async_action() */
	intrpt_state_t	prev_intrpt_state;
	mstr		tspos_pos, tstrt_pos;
	mval		zpos;
	save_xfer_entry	*entry;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(INTRPT_IN_EVENT_HANDLING != intrpt_ok_state);
	DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);
	SHOWTIME(asccurtime);
	DBGDFRDEVNT((stderr, "%d %s %s: tp_timeout_action - driving TP timeout error\n", __LINE__, __FILE__, asccurtime));
// 	assert((active == TAREF1(save_xfer_root, tptimeout).event_state)	/* TODO: find out why this assert fails */
// 		|| (pending == TAREF1(save_xfer_root, tptimeout).event_state));
	tp_clear_timeout(TRUE);
	assert(!dollar_zininterrupt);
	TAREF1(save_xfer_root, tptimeout).event_state = not_in_play;
	DBGDFRDEVNT((stderr, "%d %s %s: tp_timeout_action - changing pending to event_state: %d\n", __LINE__, __FILE__, asccurtime,
		TAREF1(save_xfer_root, tptimeout).event_state));
	ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
	if (dollar_tlevel)	/* if the transaction has completed no need for the error */
	{
		GET_MASTER_TSTART(&tstrt_pos);
		GET_TS_POSITION(&tspos_pos);
		getzposition(&zpos);
		DBGDFRDEVNT((stderr, "%d %s %s: sending TPTIMEOUT\n", __LINE__, __FILE__, asccurtime));
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) MAKE_MSG_ERROR(ERR_TPTIMEOUT), 10, dollar_trestart,
			TREF(tptimeout_intervals) - TREF(tptime_intervals_left), TREF(tptimeout_intervals),
			TREF(dollar_zmaxtptime), RTS_ERROR_MSTR(&zpos.str), RTS_ERROR_MSTR(&tstrt_pos),
			RTS_ERROR_MSTR(&tspos_pos));
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(12) MAKE_MSG_ERROR(ERR_TPTIMEOUT), 10, dollar_trestart,
			TREF(tptimeout_intervals) - TREF(tptime_intervals_left), TREF(tptimeout_intervals),
			TREF(dollar_zmaxtptime), RTS_ERROR_MSTR(&zpos.str), RTS_ERROR_MSTR(&tstrt_pos),
			RTS_ERROR_MSTR(&tspos_pos));
	}
}
