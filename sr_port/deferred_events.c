/****************************************************************
 *								*
 * Copyright (c) 2001-2024 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2023-2026 YottaDB LLC and/or its subsidiaries.	*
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
#include "io.h"
#include <rtnhdr.h>
#include "xfer_enum.h"
#include "tp_timeout.h"
#include "deferred_events.h"
#include "interlock.h"
#include "lockconst.h"
#include "add_inter.h"
#include "op.h"
#include "fix_xfer_entry.h"
#include "have_crit.h"
#include "deferred_events_queue.h"
#include "stack_frame.h"
#include "error.h"
#include "ztimeout_routines.h"
#include "gtm_signal.h"
#include "wbox_test_init.h"

/* =============================================================================
 * EXTERNAL VARIABLES
 * =============================================================================
 */

GBLREF boolean_t		is_tracing_on;				/* M profiling */
GBLREF ch_ret_type		(*jbxm_dump_ch)();			/* Function pointer to jobexam_dump_ch */
GBLREF boolean_t		async_dm_read, tp_timeout_set_xfer;
GBLREF intrpt_state_t		intrpt_ok_state;
GBLREF io_pair			io_std_device;
GBLREF size_t			gtmMallocErrorSize;			/* Size of malloc limit violation */
GBLREF stack_frame		*frame_pointer;
GBLREF unsigned char		*gtmMallocErrorCallerid;		/* Callerid of malloc limit violation */
GBLREF unsigned char		*restart_ctxt, *restart_pc;
GBLREF void			(*tp_timeout_action_ptr)(void);
GBLREF volatile boolean_t	dollar_zininterrupt;
GBLREF volatile int4		fast_lock_count, outofband;		/* fast_lock_count protects some non-reentrant code */
GBLREF xfer_entry_t		xfer_table[];				/* transfer table */

error_def(ERR_CTRAP);
error_def(ERR_CTRLC);
error_def(ERR_MALLOCCRIT);
error_def(ERR_SOCKHANGUP);
error_def(ERR_TERMHANGUP);
error_def(ERR_TERMWRITE);
error_def(ERR_JOBINTRRQST);

/* ----------------------------------------------------------------------------
 * Establish only first received; queue others; discard multiples of the same
 * ----------------------------------------------------------------------------
 */
/* =============================================================================
 * EXPORTED FUNCTIONS
 * =============================================================================
 */
/* ------------------------------------------------------------------
 * *** INTERRUPT HANDLER ***
 * Sets up transfer table changes needed for:
 *   - Synchronous handling of asynchronous events.
 *   - Single-stepping and breakpoints
 * Parameters:
 *   - event_type specifies the event being deferred
 *   - param_val to store for in the event's array element for use by the corresponding event handler function when it gets to run
 *   - popped_entry to indicate whether the even has just been popped from the event queue
 *
 *   - the return value is TRUE if the event has been successfully set up, including if it is redundant, i.e. already set up
 * ------------------------------------------------------------------
 */
boolean_t xfer_set_handlers(int4  event_type, int4 param_val, boolean_t popped_entry)
{	/* Keep track of what event types have come in and deal with them appropriately */
	boolean_t	already_ev_handling;
	int4		e_type, pv;
	intrpt_state_t	prev_intrpt_state = INTRPT_OK_TO_INTERRUPT;
	save_xfer_entry	*entry;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assertpro(DEFERRED_EVENTS > event_type);
	if (WBTEST_ENABLED(WBTEST_POPPED_EVENT_JOBINTERRUPT) && popped_entry && (INTRPT_IN_EVENT_HANDLING != intrpt_ok_state)
		&& ((ztimeout == event_type) || (tptimeout == event_type)) && !dollar_zininterrupt
		&& (0 == (gtm_wbox_input_test_case_count++ % 2)))
	{	/* Act as if a SIGUSR1 arrived after "try_event_pop" took "event_type" off the queue and before this call. Only
		 * every other such "event_type" gets the job interrupt, so that "event_type" can take effect after the job
		 * interrupt.
		 */
		(void)xfer_set_handlers(jobinterrupt, SIGUSR1, FALSE);	/* as "jobinterrupt_event" does for a SIGUSR1 */
	}
	entry = &TAREF1(save_xfer_root, event_type);
	entry->param_val = param_val;
	if ((INTRPT_IN_EVENT_HANDLING == intrpt_ok_state) && !popped_entry && (no_event != event_type))
	{	/* events already in flux - stash this "as is" in the record for this event */
		if (not_in_play == entry->event_state)
			entry->event_state = signaled;
		DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - stashed: %d with state: %d\n", __LINE__, __FILE__, event_type,
			TAREF1(save_xfer_root, event_type).event_state));
		return TRUE;						/* return value currently only used by tp_timeout.c */
	}
	/* WARNING! AIO sets multi_thread_in_use which disables DEFER_INTERRUPTS, treat it like an active event */
	if (!(already_ev_handling = ((INTRPT_IN_EVENT_HANDLING == intrpt_ok_state) || multi_thread_in_use)))
		DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);	/* ensure ownership of the event mechanism */
	if (dollar_zininterrupt && (jobinterrupt == event_type))
	{	/* ignore jobinterrupt flooding; expect too many to report with DBGDFRDEVNT; might also gather a count */
		if (!already_ev_handling)
			ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
		return TRUE;
	}
	if (!already_ev_handling && (queued == entry->event_state))
	{	/* Fast path, if not already handling as queued */
		if (!popped_entry && (no_event == outofband))
		{	/* this event is at the head of the queue so pop it here */
			POP_XFER_QUEUE_ENTRY(&e_type, &pv);
			DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - popped: %d with state: %d\n", __LINE__, __FILE__,
				     e_type, TAREF1(save_xfer_root, e_type).event_state));
			DEBUG_ONLY(popped_entry = TRUE);
			if ((no_event != e_type) && (e_type != event_type))
			{
				if (not_in_play != TAREF1(save_xfer_root, e_type).event_state)
				{	/* Give the previously enqueued event priority. The code below acts on the event in "entry"
					 * with "param_val", so they must be those of the popped event too. The incoming event stays
					 * in the queue.
					 */
					assert(queued == TAREF1(save_xfer_root, event_type).event_state);
					event_type = e_type;
					entry = &TAREF1(save_xfer_root, event_type);
					param_val = pv;
				} else
					assert(FALSE);	/* the dequeued item should be active, but is not!!! */
				DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - popped event_type = %d\n", __LINE__, __FILE__,
					event_type));
			}
		}
	}
	if ((!already_ev_handling) && (no_event == outofband))
	{
		assert(!dollar_zininterrupt || (jobinterrupt != event_type));
		if (entry != (TREF(save_xfer_root_ptr))->ev_que.fl)
		{	/* no event in play so pend this one by jiggeriing the xfer_table */
			entry->event_state = pending;
			outofband = event_type;
			entry->set_fn(param_val);
			DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - xfer_table active for event type %d\n", __LINE__, __FILE__,
			     event_type));
		} else
			DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - skipping [re]queued event type %d\n", __LINE__, __FILE__,
				event_type));
		ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
		return TRUE;
	}
	if (popped_entry && !already_ev_handling && (queued == entry->event_state) && (outofband != event_type))
	{	/* TRY_EVENT_POP took "event_type" off the queue, but a different event got into "outofband" before this call,
		 * so "event_type" cannot take effect now. "event_type" is not a duplicate, and nothing else would act on
		 * "event_type", so put "event_type" back on the queue for the next TRY_EVENT_POP.
		 */
		SAVE_XFER_QUEUE_ENTRY(event_type, param_val);
		DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - requeued popped event: %d\n", __LINE__, __FILE__, event_type));
		ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
		return (no_event != outofband);
	}
	if (not_in_play != entry->event_state)
	{	/* each event only gets one chance at a time and this one is active, so discard duplicate */
		DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers - already in process event: %d with state: %d\n",
			     __LINE__, __FILE__,event_type, entry->event_state));
		if (!already_ev_handling)
			ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
		return TRUE;
	}
	if (queued != entry->event_state)
	{	/* If event is not in play, queue it. */
		entry->event_state = queued;
		SAVE_XFER_QUEUE_ENTRY(event_type, param_val);
		if (outofband == event_type)
			outofband = no_event;
		DBGDFRDEVNT((stderr, "%d %s: xfer_set_handlers: event %d queued %s %d\n",__LINE__, __FILE__, event_type,
			((jobinterrupt == event_type) ? "ahead of" : "behind"), outofband));
	}
	if (!already_ev_handling)
		ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
	return (no_event != outofband);
}

boolean_t xfer_reset_if_setter(int4 event_type)
{	/* if the transfer table has been changed to activate event_type, return it to "normal," otherwise leve it alone */
	boolean_t	already_ev_handling, res;
	int4		dummy = 0;
	intrpt_state_t	prev_intrpt_state = INTRPT_OK_TO_INTERRUPT;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	/* WARNING! AIO sets multi_thread_in_use which disables DEFER_INTERRUPTS, treat it like an active event */
	if (!(already_ev_handling = ((INTRPT_IN_EVENT_HANDLING == intrpt_ok_state) || multi_thread_in_use)))
		DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);
	switch (outofband)
	{
	case no_event:					/* no outofband to match up with */
		switch (event_type)
		{
		case jobinterrupt:
			/* The transfer table entries of a job interrupt were reset when the $ZINTERRUPT started (see
			 * "mdb_condition_handler"), so there is nothing to reset when the $ZINTERRUPT ends, as in GT.M. The
			 * callers at that point set the event state and run TRY_EVENT_POP. The result is FALSE whether
			 * "dollar_zininterrupt" is TRUE (when "unw_mv_ent" calls here) or FALSE (when
			 * "jobinterrupt_process_cleanup" calls here).
			 */
			res = FALSE;
			break;
		case ctrlc:
		case sighup:
		case sigwinch:
		case tptimeout:				/* the caller sets event_state to active */
		case ztimeout:
			res = TRUE;
			break;
		default:
			res = FALSE;
			break;
		}
		break;
	default:
		res = (event_type == outofband);
		break;
	}
	if (res)
	{	/* it's worth a try */
		DBGDFRDEVNT((stderr, "%d %s: xfer_reset_if_setter: event_type %d is first\n", __LINE__, __FILE__, event_type));
		if ((res = (active == TAREF1(save_xfer_root, event_type).event_state)))	/* WARNING: assignment */
			res = (real_xfer_reset(event_type));
		DBGDFRDEVNT((stderr, "%d %s: xfer_reset_if_setter: xfer_reset_handlers returned %d\n", __LINE__, __FILE__, res));
		if (res && (not_in_play != TAREF1(save_xfer_root, tptimeout).event_state)
			&& (queued != TAREF1(save_xfer_root, tptimeout).event_state))
		{	/* Give tptimeout some priority. A queued tptimeout stays in the queue, as interrupts are deferred here, so
			 * "xfer_set_handlers()" could not make the tptimeout pending; the next TRY_EVENT_POP does that.
			 */
			REMOVE_XFER_QUEUE_ENTRY(tptimeout);				/* don't leave it in the queue */
			if (pending != TAREF1(save_xfer_root, tptimeout).event_state)
			{
				dummy = 0;
				xfer_set_handlers(tptimeout, dummy, TRUE);		/* param_val not used, hence dummy */
			}
		}
	} else
		DBGDFRDEVNT((stderr, "%d %s: xfer_reset_if_setter: event_type %d is but waiting event is %d\n", __LINE__, __FILE__,
			event_type, outofband));
	if (!already_ev_handling)
		ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
	return res;
}

/* ------------------------------------------------------------------
 * Reset transfer table to normal settings.
 *
 * - Intent: Put back all state that was or could have been changed
 *   due to prior deferral(s).
 *    - Might be preferable to implement this assumption if this routine
 *      were changed to delegate responsibility as does the
 *      corresponding set routine.
 * - If M profiling is active, some entries should be set to the
 *       op_mprof* routines.
 * - Return value indicates whether reset type matches set type.
 *   If it does not, this indicates an "abnormal" path.
 *    - Should still reset the table in this case.
* ------------------------------------------------------------------
 */
boolean_t real_xfer_reset(int4 event_type)
{
	boolean_t	already_ev_handling, cur_outofband;
	int 		e_type;
	int4		param_val, status;
	intrpt_state_t	prev_intrpt_state = INTRPT_OK_TO_INTERRUPT;
	save_xfer_entry	*entry;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	/* ------------------------------------------------------------------
	 * Note: If reset routine can preempt path from handler to
	 * set routine (e.g. clearing event before acting on it),
	 * these assertions can fail.
	 * Should not happen in current design.
	 * ------------------------------------------------------------------
	 */
	/* WARNING! AIO sets multi_thread_in_use which disables DEFER_INTERRUPTS, treat it like an active event */
	if (!(already_ev_handling = ((INTRPT_IN_EVENT_HANDLING == intrpt_ok_state) || multi_thread_in_use)))
		DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);
	assert(no_event != event_type);
	DBGDFRDEVNT((stderr, "%d %s: real_xfer_reset - event: %d\n", __LINE__, __FILE__, event_type));
	assertpro(DEFERRED_EVENTS > event_type);
	assert(pending <= TAREF1(save_xfer_root, event_type).event_state);
	if ((pending == TAREF1(save_xfer_root, zstep_pending).event_state) && (TREF(zstep_action)).str.len)
	{
		(TREF(zstep_action)).mvtype = MV_STR;
		DEBUG_ONLY(cur_outofband = outofband);
		op_zstep(TAREF1(save_xfer_root, zstep_pending).param_val, &(TREF(zstep_action)));	/* reinstate ZSTEP */
		assert(outofband == cur_outofband);
		FIX_XFER_ENTRY(xf_forchk1, op_forchk1);				/* zstep does not mess with or use xf_forchk1 */
	} else
	{
		DEFER_OUT_OF_XFER_TAB(is_tracing_on);
		FIX_XFER_ENTRY(xf_ret, opp_ret);
		FIX_XFER_ENTRY(xf_retarg, op_retarg);
	}
	FIX_XFER_ENTRY(xf_forloop, op_forloop);
	DBGDFRDEVNT((stderr, "%d %s: real_xfer_reset cleared event_type: %d from event_state pending to %d\n", __LINE__, __FILE__,
		     event_type, TAREF1(save_xfer_root, event_type).event_state));
	REMOVE_XFER_QUEUE_ENTRY(event_type);
	outofband = no_event;
	if (!already_ev_handling)
		ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
	/* -------------------------------------------------------------------------
	 * Reset external event modules that need it.
	 * (Should do this in a more modular fashion.)
	 * None
	 * -------------------------------------------------------------------------
	 */
	return TRUE;
}

/* ------------------------------------------------------------------
 * Perform action corresponding to the first async event that
 * was logged.
 * ------------------------------------------------------------------
 */
/* This function can be invoked by op_*intrrpt* transfer table functions or by long-running functions that check for pending events.
 * The transfer table adjustments should be active only for a short duration between the occurrence of an outofband event
 * and the handling of it at a logical boundary where we have a captured mpc to allow and appropriate return to normal execution.
 * We don't expect to be running with those transfer table adjustmentss for more than one M-line. If "outofband" is set to 0, a
 * call to async_action below will do nothing and we will end up running with the op_*intrrpt* transfer table functions
 * indefinitely. In this case M-FOR loops are known to return incorrect results which might lead to application integrity issues.
 * It is therefore safer to assertpro, as we will at least have the core for analysis.
 */
void async_action(bool lnfetch_or_start)
{
	boolean_t	save_async_dm_read;
	intrpt_state_t	prev_intrpt_state;
	condition_handler	*tmpctxt;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	/* If "jobexam_dump_ch()" is in the condition handler stack, $ZJOBEXAM() is writing its dump. That handler stops
	 * every error of the dump, so it would lose the pending outofband event (see jobexam_process.c). Handlers that
	 * the dump establishes on top of it (for example "gtm_maxstr_ch()") pass errors on, so look through the whole
	 * stack and not only at the active handler. Leave the outofband event pending: the transfer table still points to
	 * the op_*intrrpt* functions, so the next line start after $ZJOBEXAM() handles the outofband event. No M code runs
	 * during the dump, so this is not a line start.
	 */
	for (tmpctxt = active_ch; tmpctxt >= &chnd[0]; tmpctxt--)
	{
		if (jbxm_dump_ch == tmpctxt->ch)
		{
			assert(!lnfetch_or_start);
			return;
		}
	}
	assert(INTRPT_IN_EVENT_HANDLING != intrpt_ok_state);
	save_async_dm_read = async_dm_read;
	async_dm_read = FALSE;
	DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);
	DBG_ASSERT_OUTOFBAND_NOT_QUEUED;	/* a queued event has to wait in the queue, not be recognized here */
	if (jobinterrupt == outofband)
	{
		if (dollar_zininterrupt)
		{	/* A job interrupt arrived while a $ZINTERRUPT is already running, through a window that the check
			 * of "dollar_zininterrupt" in "xfer_set_handlers" does not cover. Discard the job interrupt, as
			 * "xfer_set_handlers" would, and restart the current line.
			 */
			assert(active == TAREF1(save_xfer_root, outofband).event_state);
			real_xfer_reset(jobinterrupt);
			ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
			MUM_TSTART;
		}
		TAREF1(save_xfer_root, jobinterrupt).event_state = pending;	/* jobinterrupt gets a pass from the assert below */
	} else if ((deferred_signal != outofband) && !lnfetch_or_start)
	{	/* something other than a new line caugth this, so  */
		assert(pending >= TAREF1(save_xfer_root, outofband).event_state);
		TAREF1(save_xfer_root, outofband).event_state = pending;	/* make it pending in case it was not there yet */
	}
	DBGDFRDEVNT((stderr, "%d %s: async_action - pending event: %d active\n", __LINE__, __FILE__, outofband));
	assertpro(DEFERRED_EVENTS > outofband);
	if (lnfetch_or_start)
	{
		frame_pointer->restart_pc = frame_pointer->mpc;
		frame_pointer->restart_ctxt = frame_pointer->ctxt;
	}
	ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);				/* opening a window of race */
	if ((io_std_device.in->type == tt) && (no_event == TAREF1(save_xfer_root, defer_error).event_state))
		iott_flush(io_std_device.in);
	switch (outofband)
	{
		case jobinterrupt:
			dollar_zininterrupt = TRUE;	/* do this at every point to minimize nesting; WARNING: fallthrough*/
		case ctrlc:							/* these go from pending to active here */
			if (save_async_dm_read && (MVST_MVAL == mv_chain->mv_st_type))
				POP_MV_STENT();		/* In Direct Mode, so pop mval from top of stack to avoid memory leak */
		case ctrap:
		case defer_error:
			TAREF1(save_xfer_root, outofband).event_state = active;			/*WARNING: fallthrough */
		case sigwinch:					/* these have their own action routines that do pending -> active */
		case tptimeout:
		case ztimeout:
		case deferred_signal:
			outofband_action(lnfetch_or_start);	/* which effectively does assertpro(no_event == outofband) */
			break;
		case sighup:
			TAREF1(save_xfer_root, outofband).event_state = pending;
			outofband_action(lnfetch_or_start);	/* which effectively does assertpro(no_event == outofband) */
			break;
		case neterr_action:	/* netrror_action currently set in assembly routines placed by mdb_condition_handler */
		case zstep_pending:
		case zbreak_pending:
			assert(FALSE);	/* ZStep/Zbreak events not not really asynchronous, so they don't come here */
		case no_event:
			/* if table changed, it was not synchronized (assumes these entries are all that are be changed) */
			DEFER_INTERRUPTS(INTRPT_IN_EVENT_HANDLING, prev_intrpt_state);
			if (((xfer_table[xf_linefetch] == op_linefetch)
				|| (xfer_table[xf_linefetch] == op_zstepfetch)
				|| (xfer_table[xf_linefetch] == op_zst_fet_over)
				|| (xfer_table[xf_linefetch] == op_mproflinefetch))
				&& ((xfer_table[xf_linestart] == op_linestart)
				|| (xfer_table[xf_linestart] == op_zstepstart)
				|| (xfer_table[xf_linestart] == op_zst_st_over)
				|| (xfer_table[xf_linestart] == op_mproflinestart))
				&& ((xfer_table[xf_zbfetch] == op_zbfetch)
				|| (xfer_table[xf_zbfetch] == op_zstzb_fet_over)
				|| (xfer_table[xf_zbfetch] == op_zstzbfetch))
				&& ((xfer_table[xf_zbstart] == op_zbstart)
				|| (xfer_table[xf_zbstart] == op_zstzb_st_over)
				|| (xfer_table[xf_zbstart] == op_zstzbstart))
				&& ((xfer_table[xf_forchk1] == op_forchk1)
				|| (xfer_table[xf_forchk1] == op_mprofforchk1))
				&& (xfer_table[xf_forloop] == op_forloop)
				&& ((xfer_table[xf_ret] == opp_ret)
				|| (xfer_table[xf_ret] == opp_zst_over_ret)
				|| (xfer_table[xf_ret] == opp_zstepret))
				&& ((xfer_table[xf_retarg] == op_retarg)
				|| (xfer_table[xf_retarg] == opp_zst_over_retarg)
				|| (xfer_table[xf_retarg] == opp_zstepretarg)))
			{
				DEBUG_ONLY(scan_xfer_queue_entries(TRUE));	/* verify all not_in_play event states */
				ENABLE_EVENT_INTERRUPTS(prev_intrpt_state);
				return;	/* there was no event, but the transfer table does not present any either */
			}							/* WARNING: potential fallthrough */
		default:
			assertpro(FALSE && outofband);	/* see above comment for why this is needed */
	}
}
