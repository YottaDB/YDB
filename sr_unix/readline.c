/****************************************************************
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
#include <dlfcn.h>
#include <errno.h>

#include "mdef.h"
#include "op.h"
#include "io.h"
#include "iosp.h"
#include "trmdef.h"
#include "iottdef.h"
#include "iottdefsp.h"
#include "iott_edit.h"

#include "gtm_stdio.h"
#include "gtm_unistd.h"
#include "gtm_string.h"
#include "gtm_fcntl.h"
#include "gtm_stdlib.h"
#include "gtm_poll.h"
#include "gtm_signal.h"
#include "gtmmsg.h"
#include "gtm_malloc.h"
#include "gtmio.h"

#include "eintr_wrappers.h" //CLOSE
#include "ydb_logical_truth_value.h"
#include "ydb_trans_log_name.h"
#include "wbox_test_init.h"
#include "gtmimagename.h"
#include "stringpool.h"
#include "deferred_events_queue.h"
#include "cli.h"
#include "invocation_mode.h"

#include "readline.h"

/*
 * DIRECT MODE READLINE TASKS
 * --------------------------
 * [x]: dlopen
 * [x]: dlsym
 * [x]: Code to only use readline if dlopen succeeds
 * [x]: Seperate code into its own file
 * [x]: Header file
 * [x]: Store in v and execute
 * [x]: Add in-session history
 * [x]: Ctrl-D handling
 * [x]: Readline history env variable for file
 * [x]: Readline history env variable for history length
 * [x]: Readline history load from file
 * [x]: Readline history stifle to max length
 * [x]: Readline history write to file on exit
 * [x]: Readline history de-duplication
 * [x]: Readline print history ("rec"): need to use YDB WRITE calls
 * [x]: Readline event expansion
 * [x]: Change ydb_readline to binary field
 * [x]: Change wordexp to always expand ~ only (actually wordexp removed; now we getenv("HOME"))
 * [x]: Change wordexp to construct file based on caller (dse, lke, yottadb) (actually wordexp removed; now we getenv("HOME"))
 * [x]: Readline dse
 * [x]: Readline lke
 * [x]: Readline mupip
 * [x]: Prompt for non-readline code for dse, lke, mupip (as they were decapitated)
 * [x]: dse/lke/mupip: If line is longer than 32k (MAX_LINE), issue an error
 * [ ]: dse/lke/mupip: Something to print history
 * [x]: out of band handling outside select loop
 * [x]: Handle signals properly
 * [ ]: Set-up default teminators
 * [x]: Select loop out of band handling
 * [ ]: Select call
 * [ ]: Select error handling
 * [ ]: read for select
 * [x]: UTF-8 reading/regular reading
 * [ ]: After read, wrap if exceeding ioptr_width
 * [ ]: Check for teminators
 * [ ]: If termnator (different for UTF-8),
 *      - Maybe discard CRLF
 *      - Issue newlines for next read
 * [ ]: Migrate iott_read also to use readline
 * [ ]: Add READLINE device parameter
 * [x]: Handle backspace
 * [x]: Handle ESC sequences (up down, etc)
 * [x]: Handle CTRL-A,E etc.
 * [x]: Handle Insert/Append
 * [x]: Handle redisplay after insert/append
 * [x]: Update cursor position
 * [x]: Update total string length
 * [x]: Update $X
 * [x]: Move cursor
 * [x]: Update $Y
 * [x]: Reset Terminal for next read
 * [ ]: Debugging output (with yottadb -version): Readline version
 * [ ]: Debugging output (with yottadb -version): Readline history location
 */

GBLREF io_pair 			io_curr_device;
GBLREF spdesc			stringpool;
GBLREF volatile int4		outofband;
GBLREF volatile boolean_t	dollar_zininterrupt;
GBLREF	volatile boolean_t	sigwinch_inprog;
GBLREF int4			exi_condition;
GBLREF enum			gtmImageTypes image_type;
GBLREF sigset_t			block_worker;
#ifdef DEBUG
GBLREF boolean_t		blocksig_initialized;
#endif

/* The signal mask of the process outside the readline() calls of "readline_read_mval".
 * "readline_getc" waits for input with this mask.
 */
STATICDEF sigset_t		readline_wait_sigmask;

/* How long "readline_getc" waits for the rest of a multi-byte key if an out-of-band event is pending */
#define	READLINE_MIDCMD_WAIT_MSEC	2000

/* Call readline() from "readline_read_mval" with signals blocked. "readline_getc" lets signals in while readline waits for input
 * (see the comment there). Signals stay blocked for the rest of readline() because readline does not expect a signal there. For
 * example, a signal that interrupts the write() of the prompt makes readline lose the prompt, as readline does not write the
 * prompt again. If a signal handler does a siglongjmp() out of readline(), the siglongjmp() restores the signal mask that was in
 * effect at the sigsetjmp() in "readline_read_mval" i.e. undoes the blocking done here.
 */
#define	READLINE_WITH_SIGNALS_BLOCKED(LINE, PROMPT)						\
MBSTART {											\
	int	rc;										\
												\
	assert(blocksig_initialized);								\
	SIGPROCMASK(SIG_BLOCK, &block_worker, &readline_wait_sigmask, rc);			\
	LINE = freadline(PROMPT);								\
	SIGPROCMASK(SIG_SETMASK, &readline_wait_sigmask, NULL, rc);				\
} MBEND

LITREF gtmImageName		gtmImageNames[];

/* Signal Handling in Direct Mode
 * ------------------------------
 * Since we are using in the current iteration of the codebase the line-based
 * version of readline, there are three ways to handle signals:
 * 1. Readline can handle them, but it then forwards them to YottaDB
 * 2. We can handle them, but we need to do readline events (clean-up etc)
 * 3. Same as #2, but we need to exit readline as well using siglongjmp.
 *
 * The problem with #1 is that CTRL-C did not get handled until you pressed
 * enter, and INTRPT never got handled (readline does not handle SIGUSR1 at
 * all). So basically signals were not real time. This is a non-starter.
 *
 * #2 is closer to how we want things, but dm_read is develishly clever in what
 * it does: after a signal is received, the signal code is executed, then it goes
 * the main loop again, detects an out of band event, runs the code for the event,
 * executes the unwinder, and the unwinder calls dm_read again. #2 by itself will
 * return control to readline after the signal, which is not how dm_read works, as
 * what we want to do after the signal is check the outofband variable and run the
 * appropriate code which will then run the unwinder.
 *
 * In order for us to get functionality like the original YottaDB dm_read, we have
 * to find a way to go outside readline when a signal is received: This is how we
 * end up with using sigsetjmp and siglongjmp. sigsetjmp sets a location where we can
 * handle outofband events, and siglongjmp jumps to the setjmp location after signal
 * processing is done. The "volatile" boolean variable readline_catch_signal is set
 * to activate the longjmp ONLY WHILE readline is waiting for a key at the start of a
 * command (see "readline_getc"). Readline holds nothing but what "rl_save_state"
 * saves at that point. A siglongjmp from anywhere else inside readline would throw
 * away whatever readline was in the middle of doing e.g. a byte read from the
 * terminal but not yet stored in the line, or a line read completely but not
 * yet returned. Signals are blocked while readline does anything other than wait for
 * input (see READLINE_WITH_SIGNALS_BLOCKED), so a signal that arrives then is
 * delivered at the next wait for input or when readline returns the line.
 *
 * Note the use of readline_signal_count. The problem is that we only have a single
 * sigsetjmp, which records the current stack for siglongjmp. If multiple signals are
 * received, each adds stack levels. The last received signal will execute siglongjmp,
 * but this will result in us losing the processing for the previous signal, which
 * didn't finish processing yet--siglongjmp goes to the stack originally by sigsetjmp.
 * Counting signals in readline_signal_count ensures that we only run siglongjmp if
 * we are the last signal on the stack. See https://gitlab.com/YottaDB/DB/YDB/-/issues/1065.
 *
 * The use of sigsetjmp/siglongjmp is commonly used with readline; e.g. with Postgres
 * psql interpreter, and I modeled this implementation on it.
 *
 * In a future iteration of this code, not yet planned, we will use the alternate
 * callback interface for readline, which will allow us to use a select() call
 * (which is what dm_read does), and this will obviate the need to this fancy
 * jumping.
 *
 * Signal Handling for MUPIP/LKE/DSE
 * ---------------------------------
 * This case is much simpler. The signals used to be handled by readline first using its
 * native handler; this handler does what's needed by readline, and then forwards
 * the signals to YottaDB. SIGUSR1 (mupip interrupt) was not handled.
 *
 * But the above approach did not work (see YDB#1128 for more details) and so we instead
 * choose the same approach for MUPIP/LKE/DSE as we did for Direct Mode. And that is to
 * disable readline signal handling and enable YottaDB signal handling even for utilities.
 */

/* This function checks the env var ydb_readline and then tries to dlopen libreadline.so.
 * If everything goes fine, then we call readline_init. Sets readline_file to a file name
 * as a signal of success.
 *
 * It is called just before the first read from a terminal in direct mode or at a DSE/LKE/MUPIP prompt,
 * not at process startup. That way, a process that never reads from a terminal through readline (e.g. one
 * whose input is a file or pipe, or a "yottadb -run" that never enters direct mode) does not pay the cost of
 * loading the readline library and the history file, does not create the history file, and does not issue a
 * READLINEFILEPERM warning. Only the first call does anything; later calls return immediately.
 */
void readline_check_and_loadlib(void) {
	static boolean_t	load_attempted;	/* Only used in this function so not using STATICDEF */
	void			*readline_handle = NULL;
	boolean_t		readline_requested = FALSE;
	boolean_t		setup_succeeded = FALSE;

	if (load_attempted)
		return;
	load_attempted = TRUE;
	if (MUMPS_CALLIN == invocation_mode)
		return;
	/* $ydb_readline=1 */
	readline_requested = ydb_logical_truth_value(YDBENVINDX_READLINE, FALSE, NULL);

	if (readline_requested) {
		readline_handle = dlopen("libreadline.so", RTLD_NOW | RTLD_GLOBAL);
		if (NULL != readline_handle)
			readline_init(readline_handle);
	}

	/* The end caller need to check readline_file to be non-NULL to verify that
	 * this call succeeded */
	return;
}

/* This function
 * - dlsyms all the needed symbols from the readline library
 * - Sets up parameters to interact with the readline library
 * - Loads/creates the readline history file
 * - Sets readline_file as a signal of success
 */
void readline_init(void* handle) {
	boolean_t readline_file_creation_success = FALSE;
	int32_t readline_file_history_read_status;
	int BOL, SYM, EOL; /* beginning, start of symbols, end of list, for formatting */

	BOL				= 1;
	freadline			= dlsym(handle, "readline");
	fusing_history			= dlsym(handle, "using_history");
	fadd_history			= dlsym(handle, "add_history");
	fread_history			= dlsym(handle, "read_history");
	fappend_history			= dlsym(handle, "append_history");
	fhistory_set_pos		= dlsym(handle, "history_set_pos");
	fwhere_history			= dlsym(handle, "where_history");
	fcurrent_history		= dlsym(handle, "current_history");
	fnext_history			= dlsym(handle, "next_history");
	fhistory_get			= dlsym(handle, "history_get");
	frl_bind_key			= dlsym(handle, "rl_bind_key");
	frl_variable_bind		= dlsym(handle, "rl_variable_bind");
	frl_redisplay			= dlsym(handle, "rl_redisplay");
	fhistory_expand			= dlsym(handle, "history_expand");
	fstifle_history			= dlsym(handle, "stifle_history");
	frl_free_line_state		= dlsym(handle, "rl_free_line_state");
	frl_reset_after_signal		= dlsym(handle, "rl_reset_after_signal");
	frl_cleanup_after_signal	= dlsym(handle, "rl_cleanup_after_signal");
	frl_insert			= dlsym(handle, "rl_insert");
	frl_overwrite_mode		= dlsym(handle, "rl_overwrite_mode");
	frl_save_state			= dlsym(handle, "rl_save_state");
	frl_restore_state		= dlsym(handle, "rl_restore_state");
	frl_bind_key_in_map		= dlsym(handle, "rl_bind_key_in_map");
	frl_get_keymap			= dlsym(handle, "rl_get_keymap");
	frl_getc			= dlsym(handle, "rl_getc");
	fhistory_truncate_file		= dlsym(handle, "history_truncate_file");
	fclear_history			= dlsym(handle, "clear_history");
	fwrite_history			= dlsym(handle, "write_history");
	SYM				= 1;
	vrl_readline_name		= dlsym(handle, "rl_readline_name");
	vrl_prompt			= dlsym(handle, "rl_prompt");
	vhistory_max_entries		= dlsym(handle, "history_max_entries");
	vhistory_length			= dlsym(handle, "history_length");
	vhistory_base			= dlsym(handle, "history_base");
	vrl_catch_signals		= dlsym(handle, "rl_catch_signals");
	vrl_catch_sigwinch		= dlsym(handle, "rl_catch_sigwinch");	/* optional - not in the mandatory list below */
	vrl_startup_hook		= dlsym(handle, "rl_startup_hook");
	vrl_already_prompted		= dlsym(handle, "rl_already_prompted");
	vrl_redisplay_function		= dlsym(handle, "rl_redisplay_function");
	vrl_readline_state		= dlsym(handle, "rl_readline_state");
	vrl_getc_function		= dlsym(handle, "rl_getc_function");
	vrl_outstream			= dlsym(handle, "rl_outstream");
	EOL				= 1;

	if (!(
				BOL
				&& freadline
				&& fusing_history
				&& fadd_history
				&& fread_history
				&& fappend_history
				&& fhistory_set_pos
				&& fwhere_history
				&& fcurrent_history
				&& fnext_history
				&& fhistory_get
				&& frl_bind_key
				&& frl_variable_bind
				&& frl_redisplay
				&& fhistory_expand
				&& fstifle_history
				&& frl_free_line_state
				&& frl_reset_after_signal
				&& frl_cleanup_after_signal
				&& frl_insert
				&& frl_overwrite_mode
				&& frl_save_state
				&& frl_restore_state
				&& frl_bind_key_in_map
				&& frl_get_keymap
				&& frl_getc
				&& fhistory_truncate_file
				&& fclear_history
				&& fwrite_history
				&& SYM
				&& vrl_readline_name
				&& vrl_prompt
				&& vhistory_max_entries
				&& vhistory_length
				&& vhistory_base
				&& vrl_catch_signals
				&& vrl_startup_hook
				&& vrl_already_prompted
				&& vrl_redisplay_function
				&& vrl_readline_state
				&& vrl_getc_function
				&& vrl_outstream
				&& EOL
				))
		return;

	*vrl_catch_signals = 0; /* disable readline signal handling for Direct Mode and MUPIP/LKE/DSE */
	if (NULL != vrl_catch_sigwinch)
		*vrl_catch_sigwinch = 0; /* let YottaDB's SIGWINCH handler (SIGWINCH deviceparameter) see resizes directly */

	/* Allow conditional parsing of the ~/.inputrc file. */
	*vrl_readline_name = "YottaDB";
	/* Turn on history keeping */
	fusing_history();
	/* disable bracketed paste so that cursor doesn't jump to beginning of prompt */
	frl_variable_bind("enable-bracketed-paste", "off");
	/* readline_file is the variable used as a signal by the callers that the readline
	 * library set-up has succeeded */
	readline_file = get_readline_file();
	if (NULL != readline_file) {
		readline_file_creation_success = create_readline_file(readline_file);
		if (!readline_file_creation_success) {
			gtm_putmsg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_READLINEFILEPERM, 1, readline_file);
			gtm_free(readline_file);
			readline_file = NULL;
			return;
		}
	} else {
		return;
	}

	/* Next step will be to set the history length. This is set using the ~/.inputrc using `history-size`.
	 * If history length is zero (unlimited), stifle at 1000.
	 */
	if (0 == *vhistory_max_entries) {
		fstifle_history(1000);
	}

	/* Load readline history */
	readline_file_history_read_status = fread_history(readline_file);

	/* This should never happen (we ensured a RW file), thus the assert */
	assert(0 == readline_file_history_read_status);
	UNUSED(readline_file_history_read_status);

	/* Initialize session entry count */
	ydb_rl_entries_count = 0;

	return;
}

/* Writes history; called by various functions in YottaDB at shutdown */
void readline_write_history(void) {
	int	status;

	if (NULL != readline_file) {
		/* Clamp the number of entries to append to the file to the maximum runtime list */
		if (ydb_rl_entries_count > *vhistory_max_entries)
			ydb_rl_entries_count = *vhistory_max_entries;
		/* Append session history to readline file */
		fappend_history(ydb_rl_entries_count, readline_file);
		/* Truncate the file to 1000 entries; we have no setting right now to change this. */
		if (WBTEST_ENABLED(WBTEST_YDB_READLINE_TRUNCFAIL))
			status = ENOENT;	/* Behave as if "history_truncate_file()" failed without trimming the file */
		else
			status = fhistory_truncate_file(readline_file, 1000);
		if (0 != status) {
			/* Some readline builds have a "history_truncate_file()" that always fails without trimming the file
			 * (e.g. one that opens its temporary file without O_CREAT). Without the code below, the file would then
			 * grow without limit, and every process that loads it would take longer to start. So do the truncation
			 * here instead. Read the file as it is now (which includes the entries other concurrent sessions
			 * appended) into an empty history list that keeps only the last 1000 entries, and write that list over
			 * the file. The result is the same as what a working "history_truncate_file()" would have produced.
			 */
			fclear_history();
			fstifle_history(1000);
			if (0 == fread_history(readline_file))
				fwrite_history(readline_file);
		}
		gtm_free(readline_file);
		readline_file = NULL;
	}
}

/* This function creates the history file; the file is closed after creation.
 * The readline library will perform opening/closing the file when it's written out.
 */
boolean_t create_readline_file(char * readline_file) {
	int fd;
	int garbage_var;

	fd = OPEN3(readline_file, O_CREAT, S_IRUSR | S_IWUSR);
	if (fd >= 0) {
		CLOSE(fd, garbage_var);
		return TRUE;
	} else {
		return FALSE;
	}
}

/* Used by Direct Mode Only: readline calls this function (through "rl_getc_function") for each byte of input readline needs.
 * "readline_read_mval" calls readline() with signals blocked (see READLINE_WITH_SIGNALS_BLOCKED). This function waits for
 * input with the signals unblocked, so this wait is the only place inside readline() where a signal handler runs.
 *
 * This wait is also the only place where a signal handler is allowed to siglongjmp() out of readline to the sigsetjmp() in
 * "readline_read_mval", and the handler is allowed to do so only if the wait is on behalf of a read of the first key
 * of a command (RL_STATE_READCMD). No byte has been taken from the terminal at that point and readline is not in the middle
 * of anything, so the state that "readline_read_mval" saves and later restores is complete.
 *
 * Readline also comes here in the middle of a command e.g. for the rest of a multi-byte key sequence (an arrow key is
 * ESC [ A) or for the type-ahead that "rl_insert" batches up. What readline knows at those points is in local variables
 * of readline functions that a siglongjmp() would discard, so no siglongjmp() is allowed there. A signal handler that runs
 * then only records its out-of-band event, which the next read of the first key of a command acts upon.
 *
 * The middle of a command can last until the user types another key e.g. in a Ctrl-R search or after the ESC key. So if an
 * out-of-band event is pending there, return EOF, which is what "rl_getc" also returns for an interrupted read in the middle
 * of a command. Readline then abandons the command, keeps the line, and reads the first key of the next command. For events
 * after which the line can still be completed, first wait READLINE_MIDCMD_WAIT_MSEC for the rest of a multi-byte key, so
 * that an event between two bytes of the key does not lose the key.
 */
int readline_getc(FILE *stream)
{
	struct pollfd	poll_fd;
	int		status;
	boolean_t	read_cmd;
	int8		now, deadline;
	struct timespec	ts, wait_time;

	read_cmd = (0 != (RL_STATE_READCMD & *vrl_readline_state));
	if (read_cmd)
	{
		readline_catch_signal = TRUE;	/* From now on, a signal handler that sets "outofband" does the siglongjmp() */
		if (outofband)
		{	/* The event arrived before the above assignment, so its signal handler did not do the siglongjmp() */
			readline_catch_signal = FALSE;
			siglongjmp(readline_signal_jmp, 1);
		}
	}
	/* Wait for input here, and not in the "rl_getc" call below, as ppoll() unblocks the signals only for the duration of
	 * the wait. ppoll() does so by making "readline_wait_sigmask" (the signal mask from before READLINE_WITH_SIGNALS_BLOCKED
	 * blocked the signals) the signal mask of the process during the wait, and restoring the blocked signal mask when the
	 * wait ends. So by the time a byte is taken from the terminal, signals are blocked again. If input is already
	 * available, ppoll() returns without delivering a pending signal. Such a signal stays pending until the next wait.
	 */
	poll_fd.fd = fileno(stream);
	poll_fd.events = POLLIN;
	deadline = 0;
	do
	{
		if (read_cmd || !outofband)
		{
			status = ppoll(&poll_fd, 1, NULL, &readline_wait_sigmask);
			continue;
		}
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = ((int8)ts.tv_sec * MILLISECS_IN_SEC) + (ts.tv_nsec / NANOSECS_IN_MSEC);
		if (0 == deadline)
			deadline = now + (((deferred_signal == outofband) || (ctrlc == outofband) || (sighup == outofband))
						? 0 : READLINE_MIDCMD_WAIT_MSEC);
		wait_time.tv_sec = (now < deadline) ? ((deadline - now) / MILLISECS_IN_SEC) : 0;
		wait_time.tv_nsec = (now < deadline) ? (((deadline - now) % MILLISECS_IN_SEC) * NANOSECS_IN_MSEC) : 0;
		status = ppoll(&poll_fd, 1, &wait_time, &readline_wait_sigmask);
		/* Return EOF when the wait ends without input: either ppoll() timed out (0 == status), or a signal
		 * interrupted a wait that had no time left ("now" is taken before the ppoll(), so "now >= deadline" means
		 * the wait had a 0 timeout). A signal that interrupts the wait before the deadline loops to wait for the
		 * time that is left.
		 */
		if ((0 == status) || ((-1 == status) && (EINTR == errno) && (now >= deadline)))
			return EOF;
	} while ((-1 == status) && (EINTR == errno));
	readline_catch_signal = FALSE;
	return frl_getc(stream);	/* does not wait if the above wait found input; handles end-of-file and errors */
}

/* Used by Direct Mode Only: Read input from user into the stringpool */
void readline_read_mval(mval *v) {
	char *line;
	char line0;
	char *expansion;
	int expansion_result;
	int line_length;
	io_desc 	*io_ptr;
	d_tt_struct 	*tt_ptr;
	volatile boolean_t in_readline;	/* volatile as it is set after a sigsetjmp() and used before the next one */
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;

	io_ptr = io_curr_device.in;
	tt_ptr = (d_tt_struct *)(io_ptr->dev_sp);
	boolean_t done = FALSE;
	recall_data recall_data;

	/* finish any pending flush timers (or else we would see a newline) */
	if (io_curr_device.out->type == tt)
		iott_flush(io_curr_device.out);
	/* Have readline get its input through "readline_getc" so that signal handlers siglongjmp() to the sigsetjmp()
	 * below only at a point where it is safe to leave readline. The utilities (see "readline_read_charstar") have
	 * no such sigsetjmp() and so stay with readline's own function.
	 */
	*vrl_getc_function = readline_getc;

	do {
		/* Signal Handling destination (siglongjmp from signal handling code)
		 * outofband tested separately because a signal can be received
		 * outside the readline code, we we need to handle that too.
		 * Once we have the readline callback interface, we can take all of
		 * the setjmp/longjmp code out, as we can use a select() call like
		 * dm_read.c. */
		/* A non-zero return means we got here by a siglongjmp() out of libreadline, i.e. the out-of-band
		 * event (a MUPIP INTRPT or a SIGWINCH, the two that OUTOFBAND_RESTARTABLE() admits) interrupted
		 * the freadline() call below and libreadline holds state worth saving. Every site
		 * that jumps here (ctrlc_handler(), tt_sigwinch_event(), ydb_os_signal_handler(), jobinterrupt_event()
		 * and readline_getc()) does so only while "readline_catch_signal" is TRUE, which is only inside
		 * readline_getc(), which only libreadline calls, so this is an exact test for "we were inside
		 * libreadline". Note "readline_catch_signal" itself cannot be used for this: each of those
		 * sites sets it FALSE immediately before its siglongjmp, so it is FALSE here either way.
		 */
		in_readline = (0 != sigsetjmp(readline_signal_jmp, 1));
		if (in_readline || outofband) {
			/* Assert that the current number of active signals is
			 * now zero. We only want to run siglongjmp (which
			 * destroys the stack) if we are processing the last
			 * signal on the stack, otherwise, we end up destroying
			 * the stack of the other signals if multiple signals
			 * are being processed.
			 * See https://gitlab.com/YottaDB/DB/YDB/-/issues/1065
			 */
			assert(0 == readline_signal_count);
			/* Handle signals */
			if (outofband) {
				if (OUTOFBAND_RESTARTABLE(outofband)) {
					/* Save libreadline's state only if the out-of-band event interrupted a freadline() call AND
					 * libreadline had finished setting itself up when it did. Both halves matter, and
					 * both are the SIGSEGV of YDB#1269.
					 *
					 * "in_readline": when "outofband" was set outside libreadline, libreadline might
					 * never even have been initialized, so saving its state now and restoring it on the
					 * way back in would overwrite the live globals that rl_initialize() is about to set
					 * up.
					 *
					 * rl_readline_state: being inside freadline() is not on its own enough. On the FIRST
					 * such call, readline() spends its opening moments inside rl_initialize(), which
					 * sets rl_instream, rl_outstream and rl_line_buffer early but does not allocate
					 * rl_executing_keyseq until it is nearly done, after _rl_init_terminal_io() and
					 * rl_read_init_file() -- terminal ioctls and parsing ~/.inputrc, so not a narrow
					 * window. An event landing there is inside freadline() yet finds a half-built
					 * libreadline: rl_save_state() captures a NULL rl_executing_keyseq, and restoring
					 * it puts that NULL back over the pointer rl_initialize() has since allocated, which
					 * readline_internal_char() then writes through. RL_STATE_INITIALIZED is set only
					 * once rl_initialize() has finished, and is never unset afterwards, so this costs
					 * nothing after the first read.
					 */
					if (in_readline && (RL_STATE_INITIALIZED & *vrl_readline_state)) {
						unsigned char *readline_text_before_interrupt;

						/* SIGUSR1/mupip intrpt (or SIGWINCH): save state if jobinterrupt/sigwinch *
						 * See my message to the maintainer on how to do this. *
						 * https://lists.gnu.org/archive/html/bug-readline/2023-09/msg00002.html *
						 */
						/* Clean line state (cleans undo list--memory issue if we don't do that) */
						frl_free_line_state();

						/* Get the state from Readline and save */
						ydb_readline_state = gtm_malloc(sizeof(struct readline_state));
						frl_save_state(ydb_readline_state);

						/* But extract string from readline as it will be overwritten in _rl_init_line_state
						 * next time we use readline() call:
						 *  741   the_line = rl_line_buffer;
						 *  742   the_line[0] = 0; <--Here
						 */
						readline_text_before_interrupt = system_malloc(ydb_readline_state->buflen + 1);
						strncpy((char *)readline_text_before_interrupt, ydb_readline_state->buffer,
								ydb_readline_state->buflen);
						readline_text_before_interrupt[ydb_readline_state->buflen] = '\0';

						/* Save our string in tt_state_save, so we can replace Readline's overwritten string
						 * with ours in the function hook readline_after_zinterrupt_startup_hook.
						 */
						tt_ptr->tt_state_save.buffer_start = readline_text_before_interrupt;

						/* We get rid of the prompt as we don't need it (it's always (TREF(gtmprompt)).addr).
						 * We are not supposed to touch rl_prompt, but there is no other way to prevent doing
						 * readline from doing another free() on the prompt, which results in an ASAN double free error.
						 */
						system_free(ydb_readline_state->prompt);
						ydb_readline_state->prompt = NULL;
						*vrl_prompt = NULL;
					}
					/* The direct mode read was interrupted and will resume, whether or not the out-of-band
					 * event interrupted a freadline() call, and "mupintr" says exactly that: it is not about
					 * libreadline. dm_read() sets it for every restartable event (sr_unix/dm_read.c),
					 * and iott_write()/iott_wteol() raise ZINTRECURSEIO on it alone, which is what
					 * stops $ZINTERRUPT doing IO to this device. This assignment therefore stays out
					 * of the "if (in_readline)" block above and runs in both cases. If it did not run
					 * for an out-of-band event that reached us without interrupting freadline(), then $ZINTERRUPT
					 * would get no ZINTRECURSEIO and would write to $PRINCIPAL, and the
					 * "if (tt_ptr->mupintr)" block below would not run, so the prompt would be
					 * repainted. See YDB#1269.
					 */
					tt_ptr->mupintr = TRUE;
				}
				if (ctrlc == outofband) {
					/* SIGINT */
					/* Cancel current line */
					/* https://lists.gnu.org/archive/html/bug-readline/2016-04/msg00067.html */
					/* The message references rl_callback_sigcleanup(), which is applicable to the callback
					 * interface; we are using the traditional line interface, so we need to use
					 * rl_reset_after_signal()
					 */
					frl_free_line_state();
					frl_reset_after_signal();
				}
				if ((deferred_signal == outofband) || (ztimeout == outofband)) {
					/* SIGSTOP/mupip stop: Reset terminal to be pre-readline so we can go back to the shell.
					 * Also, make sure we do that for SIGALRM/$ZTIMEOUT too, as that may kick us out to the shell */
					frl_cleanup_after_signal();
				}
				if (sighup == outofband) {
					/* This is just copied from dm_read; don't know what it does exactly */
					exi_condition = -ERR_TERMHANGUP;
				}

				TAREF1(save_xfer_root, outofband).event_state = pending;
				async_action(FALSE);
			}
		}

		if (tt_ptr->mupintr) {
			/* We are coming from an interrupt; restore state to before jobinterrupt */
			int 	done;
			char	*old_string; /* to free after we replace rl_line_buffer */

			/* Interrupt happened outside of direct mode; or we overflowed the stack - Call unwinder */
			if (dollar_zininterrupt || sigwinch_inprog) {
				/* Somehow interrupts disable echo on the terminal; re-enable.
				 * That's what the funky SETTERM_IF_NEEDED, RESETTERM_IF_NEEDED do.
				 */
				SETTERM_IF_NEEDED(io_ptr, tt_ptr);
				RESETTERM_IF_NEEDED(io_ptr, EXPECT_SETTERM_DONE_TRUE);
				if (NULL != ydb_readline_state) {
					/* Don't do a free on ydb_readline_state->buffer, as the memory location will be reused
					 * by readline again.
					 */
					free(ydb_readline_state);
					ydb_readline_state = NULL;
				}
				tt_ptr->mupintr = FALSE;
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_ZINTDIRECT);
			}
			if (NULL == ydb_readline_state) {
				/* Somehow interrupts disable echo on the terminal; re-enable.
				 * That's what the funky SETTERM_IF_NEEDED, RESETTERM_IF_NEEDED do.
				 */
				SETTERM_IF_NEEDED(io_ptr, tt_ptr);
				RESETTERM_IF_NEEDED(io_ptr, EXPECT_SETTERM_DONE_TRUE);
				/* Nothing was saved on the way in, for either of the two reasons the save above is
				 * skipped: the out-of-band event reached us without interrupting a freadline() call, or
				 * it interrupted one while rl_initialize() was still running. Either way there is no
				 * partially typed line to put back and libreadline's globals are not ours to restore -
				 * restoring them anyway is the SIGSEGV of YDB#1269. $ZINTERRUPT has run by now, so drop
				 * "mupintr" and go round for an ordinary prompt and read. That is the same place the
				 * "done" case at the end of this block reaches, and it gets there without touching
				 * libreadline's globals.
				 */
				tt_ptr->mupintr = FALSE;
				continue;
			}
			/* The out-of-band event interrupted a freadline() call. libreadline set the terminal up for its own reads
			 * (no echo, no line buffering), still records that, and the terminal stayed set up that way while
			 * $ZINTERRUPT ran. So the readline() call below reads the rest of the line with the terminal as
			 * libreadline expects, and the terminal is left alone here. Putting the terminal back to its normal
			 * settings first would make the terminal echo any key typed before libreadline set the terminal up again,
			 * and libreadline would then echo the same keys a second time.
			 */
			/* Is the readline done? (i.e. interrupt received after we pressed enter) */
			done = ydb_readline_state->done;
			/* Old string (->buffer will be replaced in readline_after_zinterrupt_startup_hook) */
			old_string = ydb_readline_state->buffer;
			/* Temporarily use a different start-up hook to restore the line typed before the interrupt */
			*vrl_startup_hook = readline_after_zinterrupt_startup_hook;
			/* The first redisplay updates only libreadline's record of what is on the terminal, after which
			 * the normal redisplay function echoes the rest of the line (see "readline_after_zinterrupt_redisplay").
			 */
			*vrl_redisplay_function = readline_after_zinterrupt_redisplay;
			/* Readline call */
			/* For (TREF(gtmprompt)).addr, see below for an explanation. */
			READLINE_WITH_SIGNALS_BLOCKED(line, (TREF(gtmprompt)).addr);
			/* Now free state */
			gtm_free(ydb_readline_state);
			ydb_readline_state = NULL;
			/* Free old string from before interrupt: Cannot do it before as memory location is re-used by readline;
			 * We also need to ensure it happens AFTER rl_line_buffer gets populated in the above call, as otherwise a CTRL-C here
			 * will cancel all of this while we are in the middle leading to a free after use. If we don't get to free it, there is
			 * no harm; just a memory leak.
			 */
			system_free(old_string);
			/* if ydb_readline_state->done, this means the interrupt was sent AFTER we pressed enter on a line; if
			 * that's the case, readline will return immediately on the next read, and the line is NULL. Continue with
			 * the next read after this, otherwise we will exit the process in the line that says if (NULL == line)...
			 * This is not expected as "readline_getc" lets a signal handler interrupt readline only while readline
			 * waits for the first key of a command, and readline does not read a key once a line is done.
			 */
			assert(!done);
			if (done) {
				tt_ptr->mupintr = FALSE;
				continue;
			}
			/* This MUST be the last thing done here as it being TRUE is what prevents us from receiving interrupts
			 * while we are processing interrupts */
			tt_ptr->mupintr = FALSE;
		} else {
			/* Normal dm_read equivalent readline line call */
			*vrl_startup_hook = readline_startup_hook;
			*vrl_redisplay_function = frl_redisplay;
			/* readline_catch_signal is used by various signal handlers to siglongjmp to the
			 * sigsetjmp location above. We earlier turned off all signal handling in
			 * readline, so we have to handle everything ourselves. readline_catch_signal
			 * ensures that we only do the siglongjmp while readline waits for the first key
			 * of a command (see "readline_getc" which readline calls to get its input).
			 */
			/* TREF(gtmprompt)).addr is already null terminated
			 * line is malloc'ed by readline, and we free it after copying to stringpool.
			 */
			READLINE_WITH_SIGNALS_BLOCKED(line, (TREF(gtmprompt)).addr);
		}

		if (NULL == line) {
			/* CTRL-D pressed */
			op_wteol(1);
			op_zhalt(ERR_IOEOF, FALSE);
		}

		if (readline_is_recall(line, &recall_data)) {
			/* User typed rec/recall */
			assert((recall_data.result == recall_all) || (recall_data.result == recall_one));
			if (recall_data.result == recall_all) {
				/* recall */
				readline_print_history();
				assert(0 == recall_data.recall_number);
				assert(NULL == recall_data.recall_string);
				system_free(line);
				continue;
			} else if (NULL == recall_data.recall_string) {
				/* recall n */
				/* replace line with event !n */
				int len;

				system_free(line);
				len = snprintf(NULL, 0, "!%d", recall_data.recall_number) + 1; // NULL
				line = system_malloc(len);
				snprintf(line, len, "!%d", recall_data.recall_number);
			} else {
				/* recall xxx */
				/* replace line with event !?xxx */
				char *original_line;
				int len;

				assert(0 == recall_data.recall_number);
				/* we need to keep line pointer around until after sprintf since
				 * recall_data.recall_string is a pointer inside of it */
				original_line = line;
				len = snprintf(NULL, 0, "!?%s", recall_data.recall_string) + 1; // NULL
				line = system_malloc(len);
				snprintf(line, len, "!?%s", recall_data.recall_string);
				system_free(original_line);
			}
		}

		/* Readline expansion */
		/* Only expand if ! or ^ is at the beginning of the line, as these are otherwise valid in M code */
		line0 = line[0];
		if (('!' == line0) || ('^' == line0)) {
			expansion_result = fhistory_expand(line, &expansion);
			if (1 == expansion_result) {
				//expansion successful
				DOWRITE(tt_ptr->fildes, expansion, strlen(expansion));
				DOWRITE(tt_ptr->fildes, NATIVE_TTEOL, strlen(NATIVE_TTEOL));
				system_free(line);
				line = system_malloc(strlen(expansion) + 1);
				memcpy(line, expansion, strlen(expansion) + 1);
				done = TRUE;
			}
			else if (-1 == expansion_result) {
				//error in expansion
				DOWRITE(tt_ptr->fildes, expansion, strlen(expansion));
				DOWRITE(tt_ptr->fildes, NATIVE_TTEOL, strlen(NATIVE_TTEOL));
			}
			else if (2 == expansion_result) {
				//:p added to print the line not execute it
				DOWRITE(tt_ptr->fildes, expansion, strlen(expansion));
				DOWRITE(tt_ptr->fildes, NATIVE_TTEOL, strlen(NATIVE_TTEOL));
			}
			else {
				//No expansions took place, pass result down to YottaDB as is
				assert(0 == expansion_result);
				done = TRUE;
			}
			system_free(expansion);
		} else {
			done = TRUE;
		}
	} while (!done);

	// Move the line to the stringpool
	assert(NULL != line);
	line_length = STRLEN(line);
	ENSURE_STP_FREE_SPACE(line_length);
	v->str.addr = (char *)stringpool.free;
	memcpy(v->str.addr, line, line_length); // no NULL here as this is M String
	v->mvtype = MV_STR;
	v->str.len = line_length;
	stringpool.free += line_length;

	// Increment $Y and wrap by device length
	io_ptr->dollar.y++;
	if (0 != io_ptr->length)
		io_ptr->dollar.y %= io_ptr->length;

	// Add history
	add_single_history_item(line);

	// Reverse readline malloc
	system_free(line);
}

/* Used by MUPIP/LKE/DSE: Read input from user into *output; *output freed by caller */
void readline_read_charstar(char **output) {
	int output_len;
	char *prompt;

	prompt = gtm_malloc(gtmImageNames[image_type].imageNameLen + 3); // +3 = > , space , \0
	memcpy(prompt, gtmImageNames[image_type].imageName, gtmImageNames[image_type].imageNameLen);
	prompt[gtmImageNames[image_type].imageNameLen] = '>';
	prompt[gtmImageNames[image_type].imageNameLen + 1] = ' ';
	prompt[gtmImageNames[image_type].imageNameLen + 2] = '\0';

	//*output is free'd by the caller
	*vrl_startup_hook = readline_startup_hook;
	*output = freadline(prompt);
	gtm_free(prompt);
	if (NULL == *output) {
		/* CTRL-D pressed */
		return;
	}

	// Add history
	add_single_history_item(*output);
}

boolean_t readline_is_recall(char* input, recall_data *recall_data) {
	const char	delimiter_string[] = " \t";
	char		*recall_item = NULL;
	int		recall_number = 0, match_length = 0;
	boolean_t	match_found = FALSE;

	match_length = (uint4)strcspn((const char *)input, delimiter_string);
	/* only "rec" and "recall" should be accepted */
	if (((strlen(REC) == match_length) || (strlen(RECALL) == match_length))
			&& (0 == strncasecmp((const char *)input, RECALL, match_length)))
	{
		char	*strtokptr;
#ifdef DEBUG
		char	*delim_ptr;
#endif

		match_found = TRUE;
		DEBUG_ONLY(delim_ptr = )
			STRTOK_R((char *)input, delimiter_string, &strtokptr);
		assert(NULL != delim_ptr);
		recall_item = STRTOK_R(NULL, "", &strtokptr);
	}

	if (match_found) {
		if (NULL == recall_item) {
			recall_data->result = recall_all;
			recall_data->recall_number = 0;
			recall_data->recall_string = NULL;
		} else {
			if (!cli_is_dcm(recall_item)) {	/* Not a positive decimal number */
				recall_data->result = recall_one;
				recall_data->recall_number = 0;
				recall_data->recall_string = recall_item;
			} else { /* Positive number */
				recall_data->result = recall_one;
				recall_data->recall_number = ATOI(recall_item);
				recall_data->recall_string = NULL;
			}
		}
	}

	return match_found;
}

void readline_print_history(void) {
	HIST_ENTRY *h;
	int i;
	io_desc 	*io_ptr;
	d_tt_struct 	*tt_ptr;
	char		history_index[MAX_DIGITS_IN_INT4 + 3];
	int32_t		history_index_max_length;

	io_ptr = io_curr_device.in;
	tt_ptr = (d_tt_struct *)(io_ptr->dev_sp);

	history_index_max_length = snprintf(NULL, 0, " %d ", *vhistory_length);
	assert(history_index_max_length <= (MAX_DIGITS_IN_INT4 + 2));

	fhistory_set_pos(0);
	for (h = fcurrent_history(); NULL != h; h = fnext_history()) {
		i = fwhere_history() + *vhistory_base;
		snprintf(history_index, history_index_max_length + 1, " %d ", i); // + 1 for NULL
		DOWRITE(tt_ptr->fildes, history_index, history_index_max_length);
		DOWRITE(tt_ptr->fildes, h->line, strlen(h->line));
		DOWRITE(tt_ptr->fildes, NATIVE_TTEOL, strlen(NATIVE_TTEOL));
	}

	return;
}

/* Return readline history file path; caller must free the return */
char* get_readline_file(void) {
	char * 	     my_readline_file, *home;
	int	     len;

	home = getenv("HOME");
	if (NULL == home) {
		return NULL;
	}

	if (STRLEN(home) > PATH_MAX) {
		/* User is trying to fuzz us with an invalid HOME; ignore it and use the current directory */
		home = ".";
	}

	len = snprintf(NULL, 0, "%s/.ydb_%s_history", home, gtmImageNames[image_type].imageName) + 1; //NULL
	my_readline_file = gtm_malloc(len);
	snprintf(my_readline_file, len, "%s/.ydb_%s_history", home, gtmImageNames[image_type].imageName);
	return my_readline_file;
}

/* Add single history item to readline history but don't duplicate */
void add_single_history_item(char *input) {
	HIST_ENTRY *cur_hist;

	// Don't add empty lines
	if (0 == STRLEN(input))
		return;

	// If the first character is a space, don't add it (mirrors bash behavior)
	if (' ' == input[0])
		return;

	/* get the last item added to the history; if it is the same don't add it to the history again */
	cur_hist = fhistory_get(*vhistory_base + *vhistory_length - 1);
	if (NULL != cur_hist) {
		if (0 != strcmp(cur_hist->line, input)) {
			fadd_history(input);
			ydb_rl_entries_count++;
		}
	} else {
		fadd_history(input);
		ydb_rl_entries_count++;
	}
}

int readline_startup_hook(void) {
	boolean_t insert_mode;
	io_desc 	*io_ptr;
	d_tt_struct 	*tt_ptr;
	Keymap		current_readline_keymap;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;

	// Disable tab auto complete
	current_readline_keymap = frl_get_keymap();
	frl_bind_key_in_map('\t', frl_insert, current_readline_keymap);

	io_ptr = io_curr_device.in;

	/* LKE does not set this up; so abandon the start-up hook. */
	if (NULL == io_ptr)
		return 0;
	if (NULL == io_ptr->dev_sp)
		return 0;
	assert(tt == io_ptr->type);
	tt_ptr = (d_tt_struct *)(io_ptr->dev_sp);

	/* Reverse the job interrupt start-up hook */
	*vrl_already_prompted = 0;

	/* Insert mode from ydb_principal_editing="[NO]INSERT" */
	insert_mode = !(TT_NOINSERT & tt_ptr->ext_cap);
	if (!insert_mode) {
		/* Activate OVERWRITE mode */
		frl_overwrite_mode(1,0);
	}
	return 0;
}

/* Called after zinterrupt: start-up hook */
int readline_after_zinterrupt_startup_hook(void) {
	io_desc 	*io_ptr;
	d_tt_struct 	*tt_ptr;

	assert(NULL != ydb_readline_state);
	io_ptr = io_curr_device.in;
	tt_ptr = (d_tt_struct *)(io_ptr->dev_sp);

	/* Put saved string from before interrupt (this will be freed normally as if readline malloc'ed it in the first place) */
	ydb_readline_state->buffer = (char *)tt_ptr->tt_state_save.buffer_start;
	frl_restore_state(ydb_readline_state);
	/* libreadline starts its record of what is on the terminal afresh, from the start of a terminal line, right
	 * after this hook returns (rl_already_prompted is 0). "readline_after_zinterrupt_redisplay" then fills in that
	 * record without writing to the terminal.
	 */
	*vrl_already_prompted = 0;
	return 0;
}

/* Called after zinterrupt: redisplay hook, for the first redisplay of the readline() call that resumes the line.
 * The prompt and the line typed so far are still on the terminal as libreadline displayed them, with the cursor where
 * libreadline left it, as $ZINTERRUPT cannot write to the terminal (ZINTRECURSEIO). Have libreadline's own redisplay
 * function update libreadline's record of what is on the terminal to match, but with its output going to /dev/null, so
 * that nothing is written to the terminal. Then use the normal redisplay function for the rest of the line, so that the
 * rest of the line is echoed as it is typed.
 */
void readline_after_zinterrupt_redisplay(void) {
	FILE	*out;
	int	fd, save_fd, null_fd;

	out = *vrl_outstream;
	fflush(out);
	fd = fileno(out);
	save_fd = dup(fd);
	null_fd = open("/dev/null", O_WRONLY);
	if ((0 <= save_fd) && (0 <= null_fd) && (0 <= dup2(null_fd, fd))) {
		frl_redisplay();
		fflush(out);
		dup2(save_fd, fd);
	}
	if (0 <= null_fd)
		close(null_fd);
	if (0 <= save_fd)
		close(save_fd);
	*vrl_redisplay_function = frl_redisplay;
	return;
}
