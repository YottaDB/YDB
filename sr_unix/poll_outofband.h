/****************************************************************
 *								*
 * Copyright (c) 2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/
#ifndef POLL_OUTOFBAND_H_INCLUDED
#define POLL_OUTOFBAND_H_INCLUDED

#include <errno.h>
#include "gtm_poll.h"
#include "gtm_signal.h"
#include "wbox_test_init.h"

/* Waits like poll(), for a wait of a READ, of direct mode or of a socket WRITE /WAIT that an out-of-band event (for
 * example the Ctrl-C of a CTRAP, a MUPIP INTRPT or a $ZTIMEOUT) must end.
 *
 * The signal handler of such an event sets "outofband" and relies on the signal interrupting the wait. A signal that
 * arrives before poll() starts to wait does not interrupt poll(), so poll() would wait for its full timeout (100 seconds
 * for a terminal READ with no timeout, and forever for a WRITE /WAIT with no timeout) before the caller notices the
 * event. To close that window, this function blocks the signals, checks "outofband", and waits with ppoll(), which
 * unblocks the signals (by restoring the signal mask from before they were blocked) only for the duration of the wait.
 * A signal that arrives before the wait then stays pending until ppoll() starts to wait, and interrupts ppoll() at
 * once. readline_getc() waits the same way.
 *
 * If a file descriptor is ready, ppoll() returns without unblocking the signals, so a signal that arrives during the
 * wait, or after ppoll() found the file descriptor ready, stays pending until this function restores the signal mask,
 * and the handler of the signal runs then.
 *
 * Returns what poll() would return. If "outofband" is set before the wait or after the wait, returns -1 with errno set
 * to EINTR, so the caller handles the event as it handles a wait interrupted by a signal.
 */
static inline int poll_outofband(struct pollfd *fds, nfds_t nfds, int timeout_msec)
{
	GBLREF	volatile int4	outofband;
	GBLREF	sigset_t	block_worker;
	GBLREF	boolean_t	blocksig_initialized;
	GBLREF	int		ydb_white_box_test_case_count;

	sigset_t		savemask;
	struct timespec		timeout, *timeout_ptr;
	int			rc, status, save_errno, wb_sleeps;

	assert(blocksig_initialized);
	if (WBTEST_ENABLED(WBTEST_SLEEP_BEFORE_OUTOFBAND_POLL))
	{	/* Let the signal of an out-of-band event arrive before the wait. Stop sleeping once a file descriptor is
		 * ready, so that input typed during a READ is not delayed.
		 */
		for (wb_sleeps = 0; !outofband && (0 == poll(fds, nfds, 0))
				&& ((ydb_white_box_test_case_count * 100) > wb_sleeps); wb_sleeps++)
			SHORT_SLEEP(10);
	}
	SIGPROCMASK(SIG_BLOCK, &block_worker, &savemask, rc);
	if (outofband)
	{
		SIGPROCMASK(SIG_SETMASK, &savemask, NULL, rc);
		errno = EINTR;
		return -1;
	}
	if (0 > timeout_msec)
		timeout_ptr = NULL;	/* a negative timeout means no timeout, as with poll() */
	else
	{
		timeout.tv_sec = timeout_msec / MILLISECS_IN_SEC;
		timeout.tv_nsec = (long)(timeout_msec % MILLISECS_IN_SEC) * NANOSECS_IN_MSEC;
		timeout_ptr = &timeout;
	}
	status = ppoll(fds, nfds, timeout_ptr, &savemask);
	save_errno = errno;
	SIGPROCMASK(SIG_SETMASK, &savemask, NULL, rc);	/* runs the handler of any signal that ppoll() left pending */
	if ((0 <= status) && outofband)
	{	/* Let the caller handle the event first. For example, the input that ppoll() found on a terminal might be
		 * gone, as a Ctrl-C flushes terminal input, and then a read() of a terminal in non-canonical mode would
		 * wait for input with no timeout.
		 */
		save_errno = EINTR;
		status = -1;
	}
	errno = save_errno;
	return status;
}

#endif
