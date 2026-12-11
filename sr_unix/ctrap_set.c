/****************************************************************
 *								*
 * Copyright (c) 2001-2022 Fidelity National Information	*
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
#include <sys/types.h>
#include "xfer_enum.h"
#include "have_crit.h"
#include "deferred_events_queue.h"
#include "deferred_events.h"
#include "fix_xfer_entry.h"
#include "op.h"
#include "gtmio.h"
#include "io.h"
#include "gtmimagename.h"

/* ------------------------------------------------------------------
 * Set flags and transfer table for synchronous handling of  ctrap.
 * Should be called only from set_xfer_handlers.
 * ------------------------------------------------------------------
 */
GBLREF	volatile int4 		outofband;
GBLREF	xfer_entry_t		xfer_table[];

void ctrap_set(int4 ob_char)
{
	int4	event_type;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(INTRPT_IN_EVENT_HANDLING == intrpt_ok_state);
	/* "xfer_set_handlers" sets "outofband" to the event (ctrap or sighup) before it invokes this function, so this
	 * function does not queue the event, even in a $ZINTERRUPT handler or behind a jobinterrupt, because the READ that gets
	 * the character ("iott_readfl") acts on the event right away, and with no READ the transfer table entries set below
	 * act on it at the next M line. The event comes from "outofband", not from "ob_char", because a CTRAP can name any
	 * control character, not just <CTRL-C>, so "ob_char" does not tell ctrap and sighup apart.
	 */
	event_type = outofband;
	assert((ctrap == event_type) || (sighup == event_type));
	DBGDFRDEVNT((stderr, "%d %s: ctrap_set - NOT deferred\n", __LINE__, __FILE__));
	TAREF1(save_xfer_root, event_type).param_val = ob_char;
	DEFER_INTO_XFER_TAB;
	DBGDFRDEVNT((stderr, "%d %s: ctrap_set - pending xfer entries for event %d - outofband: %d\n", __LINE__, __FILE__,
		     event_type, outofband));
#	ifdef DEBUG
	if (ydb_white_box_test_case_enabled && (WBTEST_ZTIM_EDGE == ydb_white_box_test_case_number))
		DBGFPF((stderr, "# ctrap_set: set the xfer entries for ctrap\n"));
#	endif
}
