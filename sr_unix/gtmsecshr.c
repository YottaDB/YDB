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

/********************************************************************************************
 * W A R N I N G  ---  W A R N I N G  --- W A R N I N G --- W A R N I N G --- W A R N I N G *
 *											    *
 * This routine (gtmsecshr) runs as setuid to root to perform various functions on behalf   *
 * of GT.M processes. Extreme care must be taken to prevent all forms of deceptive access,  *
 * linking with unauthorized libraries, etc. Same applies to anything it calls.		    *
 *											    *
 * W A R N I N G  ---  W A R N I N G  --- W A R N I N G --- W A R N I N G --- W A R N I N G *
 ********************************************************************************************/


#include "mdef.h"
#include "main_pragma.h"

#include <sys/time.h>
#include <sys/shm.h>
#include <sys/sem.h>
#include "gtm_stat.h"
#include "gtm_socket.h"
#include <sys/param.h>
#if !defined(_AIX) && !defined(__linux__) && !defined(__hpux) && !defined(__CYGWIN__) && !defined(__MVS__)
# include <siginfo.h>
#endif
#include "gtm_syslog.h"
#include "gtm_limits.h"
#include "gtm_stdlib.h"
#include "gtm_signal.h"
#include "gtm_sem.h"
#include "gtm_string.h"
#include "gtm_un.h"
#include "gtm_fcntl.h"
#include <errno.h>
#include "gtm_time.h"
#include "gtm_unistd.h"
#include "gtm_stdio.h"
#include "gtm_permissions.h"
#include "gtm_poll.h"

#if defined(__MVS__)
# include "gtm_zos_io.h"
#endif
#include "cli.h"
#include "error.h"
#include "gtm_logicals.h"
#include "io.h"
#include "gtmsecshr.h"
#include "gdsroot.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "db_header_conversion.h"
#include "filestruct.h"
#include "mutex.h"
#include "iosp.h"
#include "gt_timer.h"
#include "gtm_c_stack_trace.h"
#include "eintr_wrappers.h"
#include "eintr_wrapper_semop.h"
#include "gtmimagename.h"
#include "util.h"
#include "send_msg.h"
#include "generic_signal_handler.h"
#include "gtmmsg.h"
#include "have_crit.h"
#include "sig_init.h"
#include "gtmio.h"
#include "common_startup_init.h"
#include "gtm_threadgbl_init.h"
#include "hashtab.h"
#include "fork_init.h"
#include "jnl.h"
#include "repl_msg.h"			/* needed by gtmsource.h */
#include "gtmsource.h"			/* for anticipatory_freeze.h */
#include "anticipatory_freeze.h"
#ifdef UTF8_SUPPORTED
# include "gtm_icu_api.h"
# include "gtm_utf8.h"
#endif
#include "getjobnum.h"
#include "wbox_test_init.h"

#define execname 	"gtmsecshr"	/* this is what this executable is supposed to be called. A different name is verboten */
#define intent_open	"for open"	/* FLUSH_DB_IPCS_INFO types */
#define intent_close	"for close"

GBLDEF CLI_ENTRY	*cmd_ary = NULL; /* GTMSECSHR does not have any command tables so initialize command array to NULL */

GBLREF	int			gtmsecshr_sockfd;
GBLREF	struct sockaddr_un	gtmsecshr_sock_name;
GBLREF	int			gtmsecshr_sockpath_len;
GBLREF	key_t			gtmsecshr_key;
GBLREF	uint4			process_id;
GBLREF	boolean_t		need_core;
GBLREF	boolean_t		first_syslog;		/* Defined in util_output.c */
GBLREF	char			gtm_dist[GTM_PATH_MAX];
GBLREF	unsigned int		gtm_dist_len;
GBLREF	boolean_t		gtm_dist_ok_to_use;

LITREF	char			gtm_release_name[];
LITREF	int4			gtm_release_name_len;

static	volatile int		gtmsecshr_timer_popped;
static	int			gtmsecshr_socket_dir_len;

void clean_client_sockets(char *path);
void gtmsecshr_exit (int exit_code, boolean_t dump);
void gtmsecshr_init(char_ptr_t argv[], char **rundir, int *rundir_len);
void gtmsecshr_timer_handler(TID tid, int4 len, void *data);
void gtmsecshr_signal_handler(int sig, siginfo_t *info, void *context);
boolean_t validate_ipc_fields(sgmnt_data_ptr_t csd, gtmsecshr_mesg *buf);
void wb_secshr_force_field_check_fail(sgmnt_data_ptr_t csd, gtmsecshr_mesg *buf, int case_count);
ZOS_ONLY(boolean_t gtm_tag_error(char *filename, int realtag, int desiredtag);)

error_def(ERR_ASSERT);
error_def(ERR_BADTAG);
error_def(ERR_DBFILOPERR);
error_def(ERR_DBNOTGDS);
error_def(ERR_DBFLCORRP);
error_def(ERR_GTMASSERT);
error_def(ERR_GTMASSERT2);
error_def(ERR_GTMCHECK);
error_def(ERR_GTMSECSHR);
error_def(ERR_GTMSECSHRBADDIR);
error_def(ERR_GTMSECSHRCHDIRF);
error_def(ERR_GTMSECSHRDMNSTARTED);
error_def(ERR_GTMSECSHRFORKF);
error_def(ERR_GTMSECSHRGETSEMFAIL);
error_def(ERR_GTMSECSHRISNOT);
error_def(ERR_GTMSECSHRNOARG0);
error_def(ERR_GTMSECSHROPCMP);
error_def(ERR_GTMSECSHRRECVF);
error_def(ERR_GTMSECSHRREMFILE);
error_def(ERR_GTMSECSHRREMSEM);
error_def(ERR_GTMSECSHRREMSEMFAIL);
error_def(ERR_GTMSECSHRREMSHM);
error_def(ERR_GTMSECSHRSCKSEL);
error_def(ERR_GTMSECSHRSEMGET);
error_def(ERR_GTMSECSHRSENDF);
error_def(ERR_GTMSECSHRSHMCONCPROC);
error_def(ERR_GTMSECSHRSOCKET);
error_def(ERR_GTMSECSHRSRVFID);
error_def(ERR_GTMSECSHRSRVFIL);
error_def(ERR_GTMSECSHRSSIDF);
error_def(ERR_GTMSECSHRSTART);
error_def(ERR_GTMSECSHRSUIDF);
error_def(ERR_GTMSECSHRTMOUT);
error_def(ERR_GTMSECSHRTMPPATH);
error_def(ERR_GTMSECSHRUPDDBHDR);
error_def(ERR_MEMORY);
error_def(ERR_OUTOFSPACE);
error_def(ERR_STACKOFLOW);
error_def(ERR_SYSCALL);
error_def(ERR_TEXT);

/* Note that this condition handler is not really properly setup as a condition handler
 * in that it has none of the required condition handler macros in it. It's job is just
 * to perform shutdown logic when it is called. No further handlers are called hence
 * the streamlined nature.
 */
CONDITION_HANDLER(gtmsecshr_cond_hndlr)
{
	START_CH(TRUE);
	gtmsecshr_exit(arg, DUMPABLE ? TRUE : FALSE);
}

/* If there was a leftover socket, the client will append a lower case letter
 * which we take as a flag to delete all sockets for the current client pid
 */
void clean_client_sockets(char *path)
{
	char	last, suffix;
	int	len, sock_prefix_len;

	len = STRLEN(path);
	/* 
	 * Refuse to unlink anything that doesn't match the expected pattern.
	 */
	sock_prefix_len =  gtmsecshr_socket_dir_len + STR_LIT_LEN(GTMSECSHR_SOCK_PREFIX);
	if ((len <= sock_prefix_len) || (0 != memcmp(gtmsecshr_sock_name.sun_path, path, sock_prefix_len))
		|| (NULL != memchr(path + sock_prefix_len, '/', len - sock_prefix_len)))
		return;
	last = path[len - 1];
	for (suffix = 'a'; last > suffix; suffix++)
	{
		path[len - 1] = suffix;		/* OK since main loop is done with this */
		UNLINK(path);			/* We could care less about errors */
	}
	path[len - 1] = '\0';			/* The normal name for the pid */
	UNLINK(path);
	return;
}

/* For gtmsecshr, override this routine since crit doesn't exist here */
uint4 have_crit(uint4 crit_state)
{
	return 0;
}
/* For gtmsecshr, no forking but still allow to create a core */
void gtm_fork_n_core(void)
{	/* Should we switch to an otherwise unpriv'd id of some sort and chdir to create the core
	 * in say $gtm_dist ?
	 */
	DUMP_CORE;
}

/* Main gtmsecshr entry point.
 *
 * Note the functions in util_output know the caller is gtmsecshr so ALL messages flushed through it
 * automatically go to syslog. There is no flat-file logging.
 */
int main(int argc, char_ptr_t argv[])
{
	int			pollstat;
	int			save_errno;
	int			recv_complete, send_complete;
	int			num_chars_recd, num_chars_sent, rundir_len;
	TID			timer_id;
	GTM_SOCKLEN_TYPE	client_addr_len;
	char			*recv_ptr, *send_ptr, *rundir;
	struct sockaddr_un	client_addr;
	gtmsecshr_mesg		mesg;
	int			poll_timeout;
	nfds_t			poll_nfds;
	struct pollfd		poll_fdlist[1];
	DCL_THREADGBL_ACCESS;

	GTM_THREADGBL_INIT;
	assert((0 <= GTMSECSHR_MESG_TIMEOUT) && (MAXPOSINT4 >= GTMSECSHR_MESG_TIMEOUT));
	common_startup_init(GTMSECSHR_IMAGE); 	/* Side-effect : Sets skip_dbtriggers = TRUE if platorm lacks trigger support */
	err_init(gtmsecshr_cond_hndlr);
	gtmsecshr_init(argv, &rundir, &rundir_len);
	timer_id = (TID)main;
	while (TRUE)
	{
		gtmsecshr_timer_popped = FALSE;
		poll_fdlist[0].fd = gtmsecshr_sockfd;
		poll_fdlist[0].events = POLLIN;
		poll_nfds = 1;
		poll_timeout = MAX_TIMEOUT_VALUE * MILLISECS_IN_SEC; 	/* Restart timeout each interation for platforms that save
									 * unexpired time when select exits.
									 */
		pollstat = poll(&poll_fdlist[0], poll_nfds, poll_timeout);
		if (0 > pollstat)
			RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(6) ERR_GTMSECSHR, 1, process_id, ERR_GTMSECSHRSCKSEL, 0, errno);
		else if (0 == pollstat)
		{
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_GTMSECSHRTMOUT);
			gtmsecshr_exit(0, 0);	/* Doesn't return */
		}
		recv_ptr = (char *)&mesg;
		client_addr_len = SIZEOF(struct sockaddr_un);
		DBGGSSHR((LOGFLAGS, "gtmsecshr: Select rc = %d  message timeout = %d\n", pollstat, GTMSECSHR_MESG_TIMEOUT));
		start_timer(timer_id, GTMSECSHR_MESG_TIMEOUT, gtmsecshr_timer_handler, 0, NULL);
		recv_complete = FALSE;
		do
		{	/* Note RECVFROM does not loop on EINTR return codes so must be handled */
			num_chars_recd = (int)(RECVFROM(gtmsecshr_sockfd, (void *)recv_ptr, SIZEOF(mesg), 0,
							(struct sockaddr *)&client_addr, &client_addr_len));
			save_errno = errno;
			DBGGSSHR((LOGFLAGS, "gtmsecshr: timer-popped: %d  RECVFROM rc = %d  errno = %d (only relevant if rc = "
				  "-1)\n", gtmsecshr_timer_popped, num_chars_recd, save_errno));
			if ((0 >= num_chars_recd) && (gtmsecshr_timer_popped || EINTR != save_errno))
				/* Note error includes 0 return from UDP read - should never be possible with UDP */
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(6) ERR_GTMSECSHR, 1,
					process_id, ERR_GTMSECSHRRECVF, 0, save_errno);
			if (0 < num_chars_recd)
				recv_complete = TRUE;	/* Only complete messages received via UDP datagram */
		} while (!recv_complete);
		cancel_timer(timer_id);
		assert(0 < num_chars_recd);
		service_request(&mesg, num_chars_recd, rundir, rundir_len);
		DBGGSSHR((LOGFLAGS, "gtmsecshr: service request complete - return code: %d\n", mesg.code));
		if (INVALID_COMMAND != mesg.code)
		{	/* Reply if code not overridden to mean no acknowledgement required */
			send_ptr = (char *)&mesg;
			start_timer(timer_id, GTMSECSHR_MESG_TIMEOUT, gtmsecshr_timer_handler, 0, NULL);
			send_complete = FALSE;
			do
			{
				num_chars_sent = (int)(SENDTO(gtmsecshr_sockfd, send_ptr, GTM_MESG_HDR_SIZE, 0,
							      (struct sockaddr *)&client_addr, (GTM_SOCKLEN_TYPE)client_addr_len));
				save_errno = errno;
				DBGGSSHR((LOGFLAGS, "gtmsecshr: timer-popped: %d  SENDTO rc = %d  errno = %d (only relevant if "
					  "rc = -1)\n", gtmsecshr_timer_popped, num_chars_recd, save_errno));
				if ((0 >= num_chars_sent) && (gtmsecshr_timer_popped || save_errno != EINTR))
					RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(6) ERR_GTMSECSHR, 1,
						process_id, ERR_GTMSECSHRSENDF, 0, save_errno);
				if (0 < num_chars_sent)
					send_complete = TRUE;
			} while (!send_complete);
			cancel_timer(timer_id);
		} else
			DBGGSSHR((LOGFLAGS, "gtmsecshr: SENDTO reply skipped due to mesg.code = INVALID_COMMAND\n"));
		assert(('a' > 'F') && ('a' > '9'));
		if ('a' <= client_addr.sun_path[strlen(client_addr.sun_path) - 1])
			clean_client_sockets(client_addr.sun_path);
	}
}

void gtmsecshr_init(char_ptr_t argv[], char **rundir, int *rundir_len)
{
	int		file_des, save_errno, len = 0;
	int		create_attempts = 0;
	int		secshr_sem;
	int		semop_res, rndirln, modlen;
	char		*name_ptr, *rndir, *cp, realpathbef[GTM_PATH_MAX], *realpathaft, gtmdist[GTM_PATH_MAX];
	char		*path, *chrrv;
	mode_t		old_mask;
	pid_t		pid;
	struct sembuf	sop[4];
	gtmsecshr_mesg	mesg;
	char		*gtm_tmp_ptr;
	int		status;
	int		lib_gid;
	struct stat	dist_stat_buff;
	intrpt_state_t	prev_intrpt_state;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	/* Before priv escalation need to understand how/where we were invoked in terms of module path and name.
	 *
	 * Steps:
	 *
	 * 1. Verify we are "gtmsecshr" and not a module renamed for some other purpose.
	 * 2. Verify current working dir is $gtm_dist/gtmsecshrdir.
	 * 3. Verify we are loaded from $gtm_dist (a pretense setup by the wrapper).
	 *
	 * Note when/if this module merges with its wrapper, step 2 should be modified to that extent. Note our dependence
	 * on argv[0] for correct startup directory may preclude getting rid of the wrapper. The execl*() functions allow
	 * an invocation dir to be specified that has little to nothing to do with the actual invocation.
	 */

	/* Step 1 */
	rndir = argv[0];
	rndirln = STRLEN(rndir);
	if (0 == rndirln)
	{
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_GTMSECSHRSTART, 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRNOARG0);
		gtmsecshr_exit(UNABLETODETERMINEPATH, FALSE);
	}
	for (cp = rndir + rndirln - 1; cp >= rndir; cp--)
	{
		if ('/' == *cp)
			break;
	}
	cp++;			/* Bump back past the '/' */
	modlen = (rndir + rndirln) - cp;
	if ((STRLEN(execname) != modlen) || (0 != memcmp(execname, cp, modlen)))
	{
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(7) ERR_GTMSECSHRSTART, 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRISNOT, 2, modlen, cp);
		gtmsecshr_exit(NOTGTMSECSHR, FALSE);
	}
	rndirln = rndirln - modlen - 1;
	/* Step 2 */
	realpathaft = malloc(GTM_PATH_MAX);		/* Malloc space as this dir is used later during message validations */
	memcpy(realpathbef, rndir, rndirln);		/* Need to copy before we modify it */
	realpathbef[rndirln] = '\0';			/* Terminate directory string (executable/dir name already checked) */
	chrrv = realpath(realpathbef, realpathaft);	/* Normalize dir name - eliminate all symlinks */
	if (NULL == chrrv)
	{
		save_errno = errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(8) ERR_GTMSECSHRSTART, 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRISNOT, 0, save_errno);
		gtmsecshr_exit(NOTGTMSECSHR, FALSE);
	}
	rndirln = STRLEN(realpathaft);			/* Record (new) length now that realpath has normalized the path */
	/* Temporaryily add gtmsecshrdir to exec path for verification purposes */
	memcpy(realpathaft + rndirln, GTMSECSHR_DIR_SUFFIX, SIZEOF(GTMSECSHR_DIR_SUFFIX));	/* includes null terminator */
	chrrv = getcwd(gtmdist, GTM_PATH_MAX);	/* Use gtmdist 'cause it's convenient */
	if ((NULL == chrrv) || (0 != strncmp(gtmdist, realpathaft, GTM_PATH_MAX)))
	{
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_GTMSECSHRSTART, 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRBADDIR);
		gtmsecshr_exit(BADGTMDISTDIR, FALSE);
	}
	realpathaft[rndirln] = '\0';			/* Remove gtmsecshrdir part - Put it back to supplied path ($gtm_dist) */
	*rundir = realpathaft;				/* This value for $gtm_dist is used in later validations */
	*rundir_len = rndirln;				/* .. and can be used either with this len or NULL char terminator */
	/* Step 3 */
	path = gtm_dist;
	chrrv = realpath(path, gtmdist);
	if ((NULL == chrrv) || (0 != strncmp(realpathaft, gtmdist, GTM_PATH_MAX)))
	{
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_GTMSECSHRSTART, 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRBADDIR);
		gtmsecshr_exit(BADGTMDISTDIR, FALSE);
	}
	/*
	 **** With invocation validated, begin our priviledge escalation ****
	 */
	if (-1 == setuid(ROOTUID))
	{
		save_errno = errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(10) MAKE_MSG_WARNING(ERR_GTMSECSHRSTART), 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRSUIDF, 0, ERR_GTMSECSHROPCMP, 0, save_errno);
		gtmsecshr_exit(SETUIDROOT, FALSE);
	}
	/* Before we fork, close the system log because when the facility name disappears in this middle-process,
	 * the logging capability disappears on some systems too - On others, it takes the executable name instead.
	 * Either one causes our tests to fail.
	 */
	DEFER_INTERRUPTS(INTRPT_IN_LOG_FUNCTION, prev_intrpt_state);
	CLOSELOG();
	ENABLE_INTERRUPTS(INTRPT_IN_LOG_FUNCTION, prev_intrpt_state);
	first_syslog = TRUE;
	FORK(pid);
	if (0 > pid)
	{	/* Fork failed */
		save_errno = errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(8) ERR_GTMSECSHRSTART, 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRFORKF, 0, save_errno);
		EXIT(GNDCHLDFORKFLD);
	} else if (0 < pid)
		/* This is the original process - it dies quietly (no exit handler of any sort) to isolate us */
		UNDERSCORE_EXIT(EXIT_SUCCESS);
	/****** We are now in the (isolated) child process ******/
	getjobnum();
	pid = getsid(process_id);
	gtm_dist_ok_to_use = TRUE;
	gtm_dist_len = strlen(gtm_dist);
	if ((pid != process_id) && ((pid_t)-1 == setsid()))
	{
		save_errno = errno;
		DEBUG_ONLY(util_out_print("expected sid !UL but have !UL", OPER, process_id, pid));
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(8) MAKE_MSG_WARNING(ERR_GTMSECSHRSTART), 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRSSIDF, 0, save_errno);
	}
	/* Close standard IO devices - we don't need/want them as all IO goes to operator log. Else we would have IO devices
	 * tied to whatever process started gtmsecshr up which we definitely don't want.
	 */
	CLOSEFILE(0, status);	/* No stdin */
	CLOSEFILE(1, status);	/* No stdout */
	CLOSEFILE(2, status);	/* No stderr */
	/* Init signal handling which works slightly different than in other utilities - gtmsecshr has its own handler which
	 * *calls* generic_signal_handler (which always returns for gtmsecshr) - we then drive our normal exit handling.
	 */
	sig_init(gtmsecshr_signal_handler, NULL, NULL, NULL);
	file_des = sysconf(_SC_OPEN_MAX);
	for (file_des = file_des - 1; file_des >= 3; file_des--)
	{	/* Close the file only if we have it open. This is to avoid a CLOSEFAIL error in case of
		 * trying to close an invalid file descriptor.
		 */
		CLOSEFILE_IF_OPEN(file_des, status);
	}
	if (-1 == CHDIR(P_tmpdir))	/* Switch to temporary directory as CWD */
	{
		save_errno = errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(10) MAKE_MSG_SEVERE(ERR_GTMSECSHRSTART), 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_GTMSECSHRCHDIRF, 2, LEN_AND_STR(P_tmpdir), save_errno);
		EXIT(UNABLETOCHDIR);
	}
	umask(0);
	if (0 != gtmsecshr_pathname_init(SERVER, *rundir, *rundir_len))
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(5) MAKE_MSG_SEVERE(ERR_GTMSECSHRSOCKET), 3, RTS_ERROR_LITERAL("Server path"),
			process_id);
	if (-1 == (secshr_sem = semget(gtmsecshr_key, FTOK_SEM_PER_ID, RWDALL | IPC_NOWAIT)))
	{
		secshr_sem = INVALID_SEMID;
		if ((ENOENT != errno) ||		/* Below will fail otherwise */
		    (-1 == (secshr_sem = semget(gtmsecshr_key, FTOK_SEM_PER_ID, RWDALL | IPC_CREAT | IPC_NOWAIT | IPC_EXCL))))
		{
			secshr_sem = INVALID_SEMID;
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_GTMSECSHRSEMGET, 1, errno);
			gtmsecshr_exit(SEMGETERROR, FALSE);
		}
#		ifdef DEBUG
		/* If the whitebox case is enabled let's force an error. Not to worry, gtmsecshr_exit knows it's a test and
		 * just return back to us, i.e., not actual exit.  We placed an assert in that function to verify that it
		 * properly deals with the SEMGETERROR status. Note: if an additional white box case is ever needed it needs
		 * to also be added to gtmsecshr_wrapper.c to have it passed to gtmsecshr.c.
		 */
		if (WBTEST_ENABLED(WBTEST_FORCE_SEMGETERROR))
			gtmsecshr_exit(SEMGETERROR, FALSE);
#		endif
	}
	sop[0].sem_num = 0;
	sop[0].sem_op = 0;
	sop[0].sem_flg  = IPC_NOWAIT;
	sop[1].sem_num = 0;
	sop[1].sem_op = 1;
	sop[1].sem_flg  = IPC_NOWAIT | SEM_UNDO;
	SEMOP(secshr_sem, sop, 2, semop_res, NO_WAIT);
	if (0 > semop_res)
	{
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(10) MAKE_MSG_WARNING(ERR_GTMSECSHRSTART), 3,
			RTS_ERROR_LITERAL("Server"), process_id, ERR_TEXT, 2,
			RTS_ERROR_LITERAL("server already running"), errno);
		/* If gtm_tmp is not defined, show default path */
		if ((gtm_tmp_ptr = GETENV("gtm_tmp")))		/* Warning - assignment */
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(8) ERR_GTMSECSHRTMPPATH, 2,
				RTS_ERROR_TEXT(gtm_tmp_ptr), ERR_TEXT, 2, RTS_ERROR_TEXT("(from $gtm_tmp)"));
		else
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_GTMSECSHRTMPPATH, 2, RTS_ERROR_TEXT("/tmp"));
		gtmsecshr_exit(SEMAPHORETAKEN, FALSE);
	}
	/* Get the distribution group */
	lib_gid = gtm_get_group_id(&dist_stat_buff);
	/* If it is world accessible then make mode 666 */
	if ((-1 != lib_gid) && (dist_stat_buff.st_mode & 04))
		lib_gid = -1;
	/* The socket directory comes from $gtm_tmp which the (unprivileged) invoker controls, so we must not do
	 * any path-based, symlink-following operation on the socket path after bind() creates it (a TOCTOU swap
	 * of the socket inode for a symlink would let root chmod/chown an arbitrary file).  Set the umask so
	 * bind() creates the socket file with the final mode atomically, and use lchown() for the group change.
	 * 
	 */
	old_mask = umask((-1 == lib_gid) ? 0111 : 0117);	/* socket file gets created 0666 or 0660 respectively */
	assert(0 == old_mask);
	if (0 != gtmsecshr_sock_init(SERVER))
	{	/* Restore umask, just to be safe. */
		umask(0);
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(5) MAKE_MSG_SEVERE(ERR_GTMSECSHRSOCKET), 3, RTS_ERROR_LITERAL("Server"),
					process_id);
	}
	umask(0);
	if (-1 != lib_gid)
	{
		/* Change group if different from current user group; lchown() never follows symlinks. */
		if (lib_gid != GETGID() && (-1 == LCHOWN(gtmsecshr_sock_name.sun_path, -1, lib_gid)))
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(10) MAKE_MSG_WARNING(ERR_GTMSECSHRSTART), 3,
				 RTS_ERROR_LITERAL("Server"), process_id, ERR_TEXT, 2,
				 RTS_ERROR_LITERAL("Unable to change socket file group"), errno);
	}
	name_ptr = strrchr(gtmsecshr_sock_name.sun_path, '/');
	while (*name_ptr == '/')	/* back off in case of double-slash */
		name_ptr--;
	gtmsecshr_socket_dir_len = (int)(name_ptr - gtmsecshr_sock_name.sun_path + 1);
	/* Preallocate some timer blocks. */
	prealloc_gt_timers();	/* Note we do NOT call gt_timers_add_safe_hndlrs here - don't need them or their baggage */
	/* Create communication key used in all gtmsecshr messages. Key's purpose is to eliminate cross-version
	 * communication issues.
	 */
	STR_HASH((char *)gtm_release_name, gtm_release_name_len, TREF(gtmsecshr_comkey), 0);
	/* Initialization complete */
	send_msg_csa(CSA_ARG(NULL) VARLSTCNT(7) ERR_GTMSECSHRDMNSTARTED, 5,
		gtmsecshr_key, gtm_release_name_len, gtm_release_name, *rundir_len, *rundir);
	return;
}

void gtmsecshr_exit(int exit_code, boolean_t dump)
{
	int		gtmsecshr_sem;

	if (dump)
		DUMP_CORE;
#	ifdef DEBUG
	if (!WBTEST_ENABLED(WBTEST_FORCE_SEMGETERROR))
	{
#	endif
		gtmsecshr_sock_cleanup(SERVER);
		gtmsecshr_sockfd = FD_INVALID;
#	ifdef DEBUG
	}
#	endif
	/* Only remove the semaphore if we it is ours. So, if we couldn't find/create the semaphore
	 * or we could not lock it, don't remove it
	 */
	if ((SEMGETERROR != exit_code) && (SEMAPHORETAKEN != exit_code))
	{	/* remove semaphore */
		assert(SEMGETERROR != exit_code);
		if (-1 == (gtmsecshr_sem = semget(gtmsecshr_key, FTOK_SEM_PER_ID, RWDALL | IPC_NOWAIT)))
		{
			gtmsecshr_sem = INVALID_SEMID;
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_GTMSECSHRGETSEMFAIL, 1, errno);
		}
		if (INVALID_SEMID != gtmsecshr_sem)
			if (-1 == semctl(gtmsecshr_sem, 0, IPC_RMID, 0))
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_GTMSECSHRREMSEMFAIL, 1, errno);
	}
	/* Note shutdown message taken care of by generic_signal_handler */

#	ifdef DEBUG
	/* If this is us via the white box case we just proved we did not take the above assert on the SEMGETERROR exit_code
	 * so don't actually exit - just return to continue normal processing.
	 */
	if (!WBTEST_ENABLED(WBTEST_FORCE_SEMGETERROR))
#	endif
		EXIT(exit_code);
#	ifdef DEBUG /* we done with our test so turn off doing white box cases */
	gtm_white_box_test_case_enabled = FALSE;
#	endif
}

void gtmsecshr_timer_handler(TID tid, int4 len, void *data)
{
	gtmsecshr_timer_popped = TRUE;
}

void gtmsecshr_signal_handler(int sig, siginfo_t *info, void *context)
{
	/* Do standard signal handling */
	(void)generic_signal_handler(sig, info, context);
	/* Note that we are not letting process_signal run gtm_fork_n_core. In testing,
	 * bad things occurred when the root process ran into trouble trying to fork
	 * so our object is to avoid the problem entirely and core here if we need to
	 * and if the OS will do it (Linux seems not to core if root process).
	 */
	gtmsecshr_exit(sig, need_core);
}

void service_request(gtmsecshr_mesg *buf, int msglen, char *rundir, int rundir_len)
{
	int			flags, fn_len, index, basind, save_errno, save_code;
	int			stat_res, fd, semval;
	char			*basnam, *fn;
	struct shmid_ds		temp_shmctl_buf;
	struct stat		statbuf;
	sgmnt_data		header, *csd;
	endian32_struct		check_endian;
	char			*intent, *buff;
	boolean_t		fd_opened_with_o_direct;
	uint4			fsb_size;
	ZOS_ONLY(int		realfiletag;)
	union semun		semarg;
	struct semid_ds		semctl_buf;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	save_code = buf->code;
	/* First up, validate the communication key for this gtmsecshr version */
	if (TREF(gtmsecshr_comkey) != buf->comkey)
	{
		buf->code = INVALID_COMKEY;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
			RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
			RTS_ERROR_LITERAL("Comkey not correct for this gtmsecshr version"));
		return;
	}
	/* Process code (with code specific valications) */
	switch(buf->code)
	{
#		ifdef NOT_CURRENTLY_USED
		/* Currently, M LOCK wakeup logic is disabled in the client and here. This code was not being used due to a
		 * requirement (and check) that crit was not being held. Since mlk_unlock()->mlk_wake_pending->crit_wake()
		 * runs in crit, this prevented gtmsecshr from EVER being called with this message. This code is disabled until
		 * the next gtmsecshr improvement phase which will modify M unLOCK logic to drive the wakeups only after the
		 * process has released crit. This will restore fast M LOCK wakeups for processes with a different userid than
		 * the current process which currently waits until a 100ms poll timer expires to retry the lock.
		 */
		case WAKE_MESSAGE:
			/* if (0 != validate_receiver(buf, rundir, rundir_len, save_code))
				return;		/ * buf->code already set - to be re-enabled when routine is completed */
			buf->code = 0;
			if ((-1 == kill((pid_t)buf->mesg.id, SIGALRM)) && (ESRCH != errno))
			{
				save_errno = errno;
				buf->code = save_errno;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					     RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id,
					     ERR_TEXT, 2, RTS_ERROR_LITERAL("Unable to wake up process"), save_errno);
			}
#			ifdef DEBUG
			else
				/* Output msg only in DEBUG mode as these could otherwise be frequent */
				util_out_print("[client pid !UL] Process !UL was awakened", OPER, buf->pid, buf->mesg.id);
#			endif
			break;
#		endif
		case CONTINUE_PROCESS:
			/* if (0 != validate_receiver(buf, rundir, rundir_len, save_code))
				return;		/ * buf->code already set  - to be re-enabled when routine is completed */
			buf->code = 0;
			if (0 >= buf->mesg.id)
			{	/* In the event that the requestor has sent a mesg.id <= 0, a kill() can interpret these
				 * special PID values that can target multiple processes rather than a single process for
				 * the CONTINUE_PROCESS request.
				 *
				 * Given this case is designed/intended to resume a single process, this case must be rejected
				 * to prevent unintended process-group or system-wide signal delivery that falls outside the
				 * intended operation of this request.
				 */
				buf->code = EINVAL;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					     RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id,
					     ERR_TEXT, 2,
					     RTS_ERROR_LITERAL("Unable to resume requested process: process identifier must be greater than 0"));
				break;
			}
			if ((-1 == kill((pid_t)buf->mesg.id, SIGCONT)) && (ESRCH != errno))
			{
				save_errno = errno;
				buf->code = save_errno;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					     RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id,
					     ERR_TEXT, 2,
					     RTS_ERROR_LITERAL("Unable to request process to resume processing"),
					     save_errno);
			}
#			ifdef DEBUG
			else
				/* Output msg only in DEBUG mode as these could otherwise be frequent */
				util_out_print("[client pid !UL] Process !UL was requested to resume processing", OPER,
					       buf->pid, buf->mesg.id);
#			endif
			break ;
		case REMOVE_SEM:
			semarg.buf = &semctl_buf;
			/* ID: d1713578-58e8-401e-a35b-a0db135c5cb7 */
			buf->code = (-1 == semctl((int)buf->mesg.id, 0, IPC_STAT, semarg)) ? errno : 0;
			if (buf->code)
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to stat semaphore"), buf->code);
			}
			buf->code = (-1 == (semval = semctl((int)buf->mesg.id, semctl_buf.sem_nsems - 1, GETVAL, 0))) ? errno : 0;
			if (buf->code)
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to get semaphore value"), buf->code);
				break;
			}
			if (GTM_ID != semval)
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Semaphore not owned by GT.M"));
				break;
			}
			buf->code = (-1 == semctl((int)buf->mesg.id, 0, IPC_RMID, 0)) ? errno : 0;
			if (!buf->code)
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_GTMSECSHRREMSEM, 2, buf->pid, buf->mesg.id);
			else
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to remove semaphore"), buf->code);
			}
			break;
		case REMOVE_SHM:
			buf->code = (-1 == shmctl((int)buf->mesg.id, IPC_STAT, &temp_shmctl_buf)) ? errno : 0;
			if (buf->code)
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to get shared memory statistics"), buf->code);
				break;
			} else if (1 < temp_shmctl_buf.shm_nattch)
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_GTMSECSHRSHMCONCPROC, 2,
					buf->mesg.id, temp_shmctl_buf.shm_nattch);
				buf->code = EBUSY;
				break;
			}
			buf->code = (-1 == shmctl((int)buf->mesg.id, IPC_RMID, 0)) ? errno : 0;
			if (!buf->code)
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(5) ERR_GTMSECSHRREMSHM, 3,
					buf->pid, buf->mesg.id, temp_shmctl_buf.shm_nattch);
			else
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to remove shared memory segment"), buf->code);
			}
			break;
#		ifndef MUTEX_MSEM_WAKE
		case REMOVE_FILE :
			/* This case only exists for plastforms using socket based long sleep when waiting for the
			 * critical section. The memory semaphore based sleeps do not use so cannot orphan this socket.
			 */
			for (index = 0; index < SIZEOF(buf->mesg.path); index++)
			{	/* Verify has null terminator within the message */
				if ('\0' == buf->mesg.path[index])
					break;
			}
			if ((0 == index) || (index >= SIZEOF(buf->mesg.path)) || (index != (msglen - GTM_MESG_HDR_SIZE - 1)))
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFIL, 7,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, buf->code,
					index >= SIZEOF(buf->mesg.path) ? SIZEOF(buf->mesg.path) - 1 : index,
					buf->mesg.path, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("no file name or length too long or invalid"));
				buf->code = EINVAL;
			} else
			{
				if (('/' == buf->mesg.path[index - 1]) && (1 < index))
				{	/* remove trailing slash unless only slash */
					buf->mesg.path[index - 1] = '\0';
					index--;
				}
				for (basind = index - 1; 0 <= basind; basind--)
				{
					if ('/' == buf->mesg.path[basind])
						break;
				}
				if ((0 < basind) || ((0 == basind) && ('/' == buf->mesg.path[basind])))
					basnam = &buf->mesg.path[basind + 1];
				else
					basnam = &buf->mesg.path[0];
				/* Verify:
				 *
				 * 1. File exists.
				 * 2. File is a socket.
				 * 3. Has a name prefix GT.M would use
				 * 4. File is resident in expected directory ($gtm_tmp or /tmp).
				 *
				 */
				STAT_FILE(buf->mesg.path, &statbuf, stat_res);
				if (-1 == stat_res)
				{
#					ifdef DEBUG
					if (buf->usesecshr && (ENOENT == errno))
						/* ALL unlinks for the mutex socket come thru here in this mode so if socket does
						 * not exist, just let it go.
						 */
						buf->code = 0;
					else
#					endif
					{
						save_errno = errno;
						buf->code = save_errno;
						send_msg_csa(CSA_ARG(NULL) VARLSTCNT(14) ERR_GTMSECSHRSRVFIL, 7,
							RTS_ERROR_LITERAL("Server"), process_id, buf->pid, buf->code,
							index, buf->mesg.path, ERR_TEXT, 2,
							RTS_ERROR_LITERAL("Unable to get file status"), save_errno);
					}
				} else if ((!S_ISSOCK(statbuf.st_mode)) ZOS_ONLY(|| (S_ISCHR(statbuf.st_mode))))
				{
					buf->code = EINVAL;
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFIL, 7,
						RTS_ERROR_LITERAL("Server"), process_id, buf->pid, buf->code,
						index, buf->mesg.path, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("File is not a GTM mutex socket file"));
				} else if (0 != MEMCMP_LIT(basnam, MUTEX_SOCK_FILE_PREFIX))
				{
					buf->code = EINVAL;
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFIL, 7,
						RTS_ERROR_LITERAL("Server"), process_id, buf->pid, buf->code,
						index, buf->mesg.path, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("File name does not match the naming convention for a GT.M "
								   "mutex socket file"));
				} else if (0 != memcmp(gtmsecshr_sock_name.sun_path, buf->mesg.path, gtmsecshr_socket_dir_len))
				{
					buf->code = EINVAL;
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFIL, 7,
						RTS_ERROR_LITERAL("Server"), process_id, buf->pid, buf->code,
						index, buf->mesg.path, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("File does not reside in the normal directory for a GT.M "
								     "mutex socket file"));
				} else if (buf->code = (-1 == UNLINK(buf->mesg.path)) ? errno : 0)
				{
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(14) ERR_GTMSECSHRSRVFIL, 7,
						RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code,
						RTS_ERROR_STRING(buf->mesg.path), ERR_TEXT, 2,
						RTS_ERROR_LITERAL("Unable to remove file"), buf->code);
				} else
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(5) ERR_GTMSECSHRREMFILE, 3,
						buf->pid, RTS_ERROR_STRING(buf->mesg.path));
			}
			break;
#		endif
		case FLUSH_DB_IPCS_INFO:
			/* Most of this code came from file_head_read/write.c but those routines don't follow our rules
			 * (no stdout/stderr IO) so we streamline it here.
			 */
			fn = buf->mesg.db_ipcs.fn;
			fn_len = buf->mesg.db_ipcs.fn_len;
			if ((GTM_PATH_MAX < fn_len) || ('\0' != *(fn + fn_len))
				|| (fn_len != (msglen - GTM_MESG_HDR_SIZE - offsetof(ipcs_mesg, fn[0]) - 1)))
			{
				buf->code = EINVAL;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("invalid file name argument"));
				break;
			}
			/* First open and read-in the fileheader */
			flags = O_RDWR;
			if (buf->mesg.db_ipcs.open_fd_with_o_direct)
			{
				fd_opened_with_o_direct = TRUE;
				flags = flags | O_DIRECT_FLAGS;
			} else
				fd_opened_with_o_direct = FALSE;
			OPENFILE(fn, flags, fd); /* udi not available so OPENFILE_DB not used */
			if (FD_INVALID == fd)
			{
				save_errno = buf->code = errno;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code,
					buf->mesg.id, ERR_DBFILOPERR, 2, fn_len, fn, save_errno);
				break;
			}
#			ifdef __MVS__
			if (-1 == gtm_zos_tag_to_policy(fd, TAG_BINARY, &realfiletag))
				TAG_POLICY_SEND_MSG(fn, errno, realfiletag, TAG_BINARY);
#			endif
			/* Verify is a GT.M database - validations:
			 *
			 * 1. Is a regular file (not a special type).
			 * 2. Is of a size at least as large as the file header (doesn't get fancy with this)
			 * 3. Able to read the file.
			 * 4. Verify tag at top of file denotes a GT.M database of the correct version.
			 * 5. Validate fields being set into database file (see details below).
			 * 6. Set the fields into the database.
			 * 7. Write updated database header and close the database.
			 */
			FSTAT_FILE(fd, &statbuf, save_errno);
			if (-1 == save_errno)
			{
				buf->code = save_errno;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid,
					save_code, buf->mesg.id, ERR_DBFILOPERR, 2, LEN_AND_STR(fn), save_errno);
				CLOSEFILE_RESET(fd, save_errno);	/* resets "fd" to FD_INVALID */
				break;
			}
			if (!S_ISREG(statbuf.st_mode) || (SIZEOF(header) > statbuf.st_size))
			{
				buf->code = ERR_DBNOTGDS;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid,
					save_code, buf->mesg.id, ERR_DBNOTGDS, 2, LEN_AND_STR(fn));
				CLOSEFILE_RESET(fd, save_errno);	/* resets "fd" to FD_INVALID */
				break;
			}
			if (fd_opened_with_o_direct)
			{
				fsb_size = get_fs_block_size(fd);
				DIO_BUFF_EXPAND_IF_NEEDED_NO_UDI(SGMNT_HDR_LEN, fsb_size, &(TREF(dio_buff)));
				csd = (sgmnt_data *)(TREF(dio_buff)).aligned;
			} else
				csd = &header;
			DB_LSEEKREAD(((unix_db_info *)NULL), fd, 0, csd, SGMNT_HDR_LEN, save_errno);
			if (0 == memcmp(csd->label, V6_GDS_LABEL, GDS_LABEL_SZ - 1))
				db_header_upconv(csd);
			if (0 != save_errno)
			{
				buf->code = save_errno;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid,
					save_code, buf->mesg.id, ERR_DBFILOPERR, 2, LEN_AND_STR(fn), save_errno);
				CLOSEFILE_RESET(fd, save_errno);	/* resets "fd" to FD_INVALID */
				break;
			}
			if (memcmp(csd->label, GDS_LABEL, GDS_LABEL_SZ - 1) && memcmp(csd->label, V6_GDS_LABEL, GDS_LABEL_SZ - 1))
			{	/* Verify is GT.M database file */
				buf->code = ERR_DBNOTGDS;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid,
					save_code, buf->mesg.id, ERR_DBNOTGDS, 2, LEN_AND_STR(fn));
				CLOSEFILE_RESET(fd, save_errno);	/* resets "fd" to FD_INVALID */
				break;
			}
			/* It would be easier to use the CHECK_DB_ENDIAN macro here but we'd prefer it didn't raise rts_error */
			check_endian.word32 = csd->minor_dbver;
			if (!check_endian.shorts.ENDIANCHECKTHIS)
			{
				buf->code = ERR_DBENDIAN;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid,
					save_code, buf->mesg.id, ERR_DBENDIAN, 4, fn_len, fn, ENDIANOTHER, ENDIANTHIS);
				CLOSEFILE_RESET(fd, save_errno);
				break;
			}
			/* Verify the fields to update make sense.
			 *
			 * 1. If new semid is INVALID_SEMID, then (file close):
			 *    a. New shmid should be INVALID_SHMID.
			 *    b. Both ctime fields should be zero.
			 *    c. If current value of semid in header is INVALID_SEMID, verify the other settings are also correct
			 *       for a closed database, close file.
			 *    d. If current value of semid is not INVALID_SEMID, check its value - should be <= 1 else error.
			 *    e. The current shmid should exist and have 1 attachment.
			 * 2. If new semid is *not* INVALID_SEMID then (file open):
			 *    a. Initial impulse is to check that new shmid is NOT INVALID_SHMID, but in one case which we can't
			 *       detect (standalone access of R/O DB by MUPIP INTEG and perhaps others), only the semaphore id
			 *       and ctime are modified. The shm fields are left as is.
			 *    b. If previous semid is not INVALID_SEMID, verify is same as we've been requested to update and close
			 *       with an already open message.
			 *    c. If previous semid is INVALID_SEMID, check the new semid and query its value. Should be <= 1 or
			 *       raise error.
			 *    d. Ditto for shmid and its attach value should also be <= 1.
			 */
#			ifdef DEBUG
			if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION))
			{	/* For the SECSHR_FIELD_VALIDATION wbtest, we must force a call to validate_ipc_fields
				 * where different IPC fields are modified to trigger and validate the checks within the function.
				 *
				 * The wbtest logic in validate_ipc_fields relies on the value of gtm_white_box_test_case_count to
				 * track and select which IPC field check to trigger. As such, assuming gtm_white_box_test_case_count
				 * is correctly set, each IPC field verification conditional is triggered to fail once.
				 */
				if (6 > gtm_white_box_test_case_count)
				{	/* wb test case counts 1-5 correspond to items 1c - 1e in above list, as such set new semid
					 * to INVALID_SEMID and change certain fields to trigger those checks in validate_ipc_fields.
					 */
					buf->mesg.db_ipcs.semid = INVALID_SEMID;
					buf->mesg.db_ipcs.shmid = INVALID_SHMID;
					buf->mesg.db_ipcs.gt_shm_ctime = buf->mesg.db_ipcs.gt_sem_ctime = 0;
				}
				else if (6 <= gtm_white_box_test_case_count)
				{	/* wb test case counts 6-14 correspond to items 2b - 2d in above list, as such set new semid
					 * to a non-INVALID_SEMID value and change certain fields to trigger those checks in validate_ipc_fields.
					 */
					buf->mesg.db_ipcs.semid = -12345; /* Set to an arbitrary non-INVALID_SEMID value. */
					buf->mesg.db_ipcs.gt_sem_ctime = 1;
					buf->mesg.db_ipcs.gt_shm_ctime = 0;
					buf->mesg.db_ipcs.shmid = INVALID_SHMID;
				}
			}
#			endif
			if (INVALID_SEMID == buf->mesg.db_ipcs.semid)
			{	/* Intent is to close the given database */
				intent = intent_close;
				if ((INVALID_SHMID != buf->mesg.db_ipcs.shmid) || (0 != buf->mesg.db_ipcs.gt_sem_ctime)
				    || (0 != buf->mesg.db_ipcs.gt_shm_ctime))
				{
					buf->code = EINVAL;
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
						RTS_ERROR_LITERAL("Server"), process_id,
						buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("Invalid header value combination"));
					CLOSEFILE_RESET(fd, save_errno);
					break;
				} else if (!validate_ipc_fields(csd, buf))
				{	/* Handle failure from checks for items 1c - 1e in above list with call to validate_ipc_fields.
					 *
					 * Note: validate_curr_header_fields handles individual field verification case failures, so
					 * no need to do a send_msg_csa as it's performed there before returning.
					 */
					CLOSEFILE_RESET(fd, save_errno);
					break;
				}
			} else
			{	/* Intent is to open the given database - Note if this is a standalone access of a read-only
				 * DB by such as MUPIP INTEG, only the semaphore is set, not shared memory so we must relax our
				 * checks a bit and allow the shm id and ctime to remain in "closed" state. But if shmid is
				 * specified, do validate that ctime was specified and vice-versa.
				 */
				intent = intent_open;
				if ((0 == buf->mesg.db_ipcs.gt_sem_ctime)
				    || ((INVALID_SHMID == buf->mesg.db_ipcs.shmid) && (0 != buf->mesg.db_ipcs.gt_shm_ctime))
				    || ((INVALID_SHMID != buf->mesg.db_ipcs.shmid) && (0 == buf->mesg.db_ipcs.gt_shm_ctime)))
				{
					buf->code = EINVAL;
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
						RTS_ERROR_LITERAL("Server"), process_id,
						buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("Invalid header value combination"));
					CLOSEFILE_RESET(fd, save_errno);
					break;
				} else if (!validate_ipc_fields(csd, buf))
				{	/* Handle failure from checks for items 1c - 1e in above list with call to validate_ipc_fields.
					 *
					 * Note: validate_curr_header_fields handles individual field verification case failures, so
					 * no need to do a send_msg_csa as it's performed there before returning.
					 */
					CLOSEFILE_RESET(fd, save_errno);
					break;
				}
			}
			/* Update file header fields */
			csd->semid = buf->mesg.db_ipcs.semid;
			csd->shmid = buf->mesg.db_ipcs.shmid;
			csd->gt_sem_ctime.ctime = buf->mesg.db_ipcs.gt_sem_ctime;
			csd->gt_shm_ctime.ctime = buf->mesg.db_ipcs.gt_shm_ctime;
			/* And flush the changes back out. */
			if (0 == memcmp(csd->label, V6_GDS_LABEL, GDS_LABEL_SZ - 1))
				db_header_dwnconv(csd);
			GTMSECSHR_DB_LSEEKWRITE(((unix_db_info *)NULL), fd, 0, csd, SGMNT_HDR_LEN, save_errno);
			if (0 != save_errno)
			{
				buf->code = save_errno;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id,
					buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to write database file header"), save_errno);
				CLOSEFILE_RESET(fd, save_errno);
				break;
			}
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(7) ERR_GTMSECSHRUPDDBHDR, 5,
				buf->pid, fn_len, fn, RTS_ERROR_STRING(intent));
			buf->code = 0;
			CLOSEFILE_RESET(fd, save_errno);
			break;
		default:
			send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
				RTS_ERROR_LITERAL("Server"), process_id, buf->pid,
				buf->code, buf->mesg.id, ERR_TEXT, 2,
				RTS_ERROR_LITERAL("Invalid Service Request"));
			buf->code = 0x8000;	/* Flag for no-ack required - invalid commands get no response */
	}
	return;
}

/* Service request asks gtmsecshr to send a signal to a given process. Verify (as best we can) this process is running something
 * related to GT.M. Two potential methods are used:
 *
 * 1. Target process has an execution directory the same as ours ($gtm_dist). Note it is possible a target process is doing
 *    a call-in so this test is not always TRUE but is the faster of the two tests.
 * 2. Target process has libgtmshr.{suffix} (aka GTMSHR_IMAGE_NAME from mdefsa.h) loaded which we can tell by examining the
 *    open files of the target process.
 *
 * Note - this routine is currently NOT USED as it is incomplete and not yet implemented for all platforms. We leave it in here
 * for now and plan to complete it in an upcoming version.
 */
int validate_receiver(gtmsecshr_mesg *buf, char *rundir, int rundir_len, int save_code)
{
	int	save_errno;
#	ifdef __linux__
#	  define PROCPATH_PREFIX	"/proc/"
#	  define PROCPATH_CMDLSUFFIX	"/cmdline"
#	  define PROCPATH_MAPSSUFFIX	"/maps"
	int	lnln, clrv, cmdbufln;
	FILE	*procstrm;
	char	procpath[GTM_PATH_MAX],	cmdbuf[GTM_PATH_MAX], rpcmdbuf[GTM_PATH_MAX];
	char	*ppptr, *ppptr_save, *csrv, *cptr;

	/* Check #1 - open /proc/<pid>/cmdline, read to first NULL - this is the command name */
	ppptr = procpath;
	MEMCPY_LIT(procpath, PROCPATH_PREFIX);
	ppptr += STRLEN(PROCPATH_PREFIX);
	ppptr = (char*)i2asc((uchar_ptr_t)ppptr, buf->mesg.id);
	ppptr_save = ppptr;			/* Save where adding cmdline so can replace if need to move to check #2 */
	memcpy(ppptr, PROCPATH_CMDLSUFFIX, SIZEOF(PROCPATH_CMDLSUFFIX));	/* Copy includes terminating null of literal */
	Fopen(procstrm, procpath, "r");
	if (NULL == procstrm)
	{
		save_errno = errno;
		buf->code = save_errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
			RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
			RTS_ERROR_LITERAL("Could not open /proc/<pid>/cmdline"), save_errno);
		return save_errno;
	}
	FGETS(cmdbuf, GTM_PATH_MAX, procstrm, csrv);
	if (NULL == csrv)
	{
		save_errno = errno;
		buf->code = save_errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
			RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
			RTS_ERROR_LITERAL("Could not read /proc/<pid>/cmdline"), save_errno);
		return save_errno;
	}
	FCLOSE(procstrm, clrv);
	if (-1 == clrv)
		/* Not a functional issue so just warn about it in op-log */
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(8) MAKE_MSG_WARNING(ERR_SYSCALL), 5, LEN_AND_LIT("fclose()"), CALLFROM, errno);
	lnln = STRLEN(cmdbuf);
	/* Look from the end backwards to find the last '/' to isolate the directory */
	for (cptr = cmdbuf + lnln - 1; (cptr >= cmdbuf) && ('/' != *cptr); cptr--)
		;
	cmdbufln = INTCAST(cptr - cmdbuf);
	if (0 < cmdbufln)
	{	/* Normalize the directory via realpath so comparison possible */
		cmdbuf[cmdbufln] = rpcmdbuf[0] = '\0';
		csrv = realpath(cmdbuf, rpcmdbuf);
		cmdbufln = STRLEN(rpcmdbuf);
		if ((cmdbufln == rundir_len) && (0 == memcmp(rundir, rpcmdbuf, cmdbufln)))
		{
			buf->code = 0;		/* Successful validation */
			DEBUG_ONLY(util_out_print("Successful validation of target processid !UL", OPER, buf->pid));
			return 0;
		}
	}
	/* Check #1 failed - attempt check #2 - read /proc/<pid>/maps to see if libgtmshr is there */
	memcpy(ppptr_save, PROCPATH_MAPSSUFFIX, SIZEOF(PROCPATH_MAPSSUFFIX));	/* Copy includes terminating null of literal */
	Fopen(procstrm, procpath, "r");
	if (NULL == procstrm)
	{
		save_errno = errno;
		buf->code = save_errno;
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
			RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
			RTS_ERROR_LITERAL("Could not open /proc/<pid>/cmdline"), save_errno);
		return save_errno;
	}
	/* Insert map reading code TODO */
	FCLOSE(procstrm, clrv);
	if (-1 == clrv)
		/* Not a functional issue so just warn about it in op-log */
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(8) MAKE_MSG_WARNING(ERR_SYSCALL), 5, LEN_AND_LIT("fclose()"), CALLFROM, errno);
#	endif
	return 0;
}

/* The function below aims to validate the current and requested database IPC header 
 * state before allowing FLUSH_DB_IPCS_INFO to update the database file header. 
 * This routine implements the phase 3 checks described in the FLUSH_DB_IPCS_INFO validation comments.
 *
 * The security concern is that the service request supplies IPC fields that are later copied
 * into the database header. Before doing that, verify that the request presents a 
 * sane state transition instead of blindly accepting caller-provided semid/shmid/ctime values
 * or clearing existing IPC fields.
 *
 * For a close request, where the requested semid is INVALID_SEMID, validate the current header state
 * in csd before it is cleared. If the header already says the database is closed, confirm
 * the remaining IPC fields also reflect a closed state. If the header says the database is open, 
 * then verify the current database control semaphore has an expected/acceptable value and that
 * the current shared memory segment exists with the expected attachment count.
 *
 * For an open request, where the requested semid is not INVALID_SEMID, validate that the requested
 * IPC state is consistent with the current header state, and if the database is already marked open, 
 * then the requested IPC identifiers and ctimes have to match the existing header state. 
 * In the event that the the database is marked closed, query the requested semaphore/shared memory state
 * and verify their values, attachment counts, and ctimes before allowing them to be written to the
 * database header.
 */

boolean_t validate_ipc_fields(sgmnt_data_ptr_t csd, gtmsecshr_mesg *buf)
{
	struct shmid_ds		temp_shmctl_buf;
	union semun		semarg;
	struct semid_ds		semctl_buf;
	int			nattch, semval, shmval, save_code = buf->code;
	time_t shm_ctime;

#	ifdef DEBUG
	if ((WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION)) && (0 < gtm_white_box_test_case_count))
	{
		wb_secshr_force_field_check_fail(csd, buf, gtm_white_box_test_case_count);
	}
#	endif
	if (INVALID_SEMID == buf->mesg.db_ipcs.semid)
	{	/* Validate fields 1c - 1e in the event that new semid is INVALID_SEMID. */
		if (INVALID_SEMID == csd->semid)
		{	/* Check for item 1c in the "Verify the fields to update make sense" list.
			 *
			 * If all other settings are correct for a closed database, then this request is basically trying to to close an
			 * already closed DB as verified below by the rest of the relevant header fields. If not, report db corruption.
			 */
			if ((INVALID_SHMID != csd->shmid) || (0 != csd->gt_sem_ctime.ctime) || (0 != csd->gt_shm_ctime.ctime))
			{
				buf->code = ERR_DBFLCORRP;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_DBFLCORRP, 2, RTS_ERROR_STRING(buf->mesg.path));
				return FALSE;
			}
			else
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id,
					buf->pid, buf->code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Database already closed."));
				return FALSE;
			}
		} else if (INVALID_SEMID != csd->semid)
		{	/* Check for item 1d in the "Verify the fields to update make sense" list. */
			semval = semctl(csd->semid, 0, GETVAL);
			if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (3 == gtm_white_box_test_case_count) :
					((-1 == semval) || (1 < semval)))
			{
				buf->code = (-1 == semval) ? errno : ERR_GTMSECSHRSEMGET;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_GTMSECSHRSEMGET, 1, buf->code);
				return FALSE;
			}
		}
		/* Check for item 1e in the "Verify the fields to update make sense" list. */
		if (INVALID_SHMID != csd->shmid)
		{
			shmval = shmctl(csd->shmid, IPC_STAT, &temp_shmctl_buf);
			if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (4 == gtm_white_box_test_case_count) : (-1 == shmval))
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Unable to get shared memory statistics"), buf->code);
				return FALSE;
			} else if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (5 == gtm_white_box_test_case_count) :
					(1 != temp_shmctl_buf.shm_nattch))
			{
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_GTMSECSHRSHMCONCPROC, 2,
						buf->mesg.id, temp_shmctl_buf.shm_nattch);
				buf->code = EBUSY;
				return FALSE;
			}
		}
	} else
	{	/* If new semid is not INVALID_SEMID validate fields 2b - 2d. */
		if (INVALID_SEMID != csd->semid)
		{	/* Check for item 2b in the "Verify the fields to update make sense" list.
			 *
			 * Check that the semids and sem_ctimes match to verify the new semid/shmid is the same
			 * semid/shmid as the previous, and that the two have matching "last status-change time"
			 * with comparison checks on both sem_ctimes/shm_ctimes. In such case we issue an "already open" message
			 * as suggested in item 2b. Otherwise report inconsistencies.
			 *
			 * Note: The below may need revision given that we currently accomodate shmid being INVALID in cases where only
			 * the semaphore is set, allowing for some of the below checks to be skipped.
			 */
			if ((csd->semid == buf->mesg.db_ipcs.semid)
					&& ((csd->shmid == buf->mesg.db_ipcs.shmid) || (INVALID_SHMID == buf->mesg.db_ipcs.shmid)))
			{
				if ((csd->gt_sem_ctime.ctime == buf->mesg.db_ipcs.gt_sem_ctime)
						&& ((csd->gt_shm_ctime.ctime == buf->mesg.db_ipcs.gt_shm_ctime) || (INVALID_SHMID == buf->mesg.db_ipcs.shmid)))
				{	/* Both shmid/semid and both status-change time match, send to requestor that db already open.
					 *
					 * NOTE: while not as a direct result of this request, the requestor's goal has already been achieved,
					 * so just send a 'Database already open.' message, and treat the request as a success.
					 */
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
						RTS_ERROR_LITERAL("Server"), process_id,
						buf->pid, buf->code, buf->mesg.id, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("Database already open."));
					return TRUE;
				} else if ((csd->gt_sem_ctime.ctime != buf->mesg.db_ipcs.gt_sem_ctime)
						|| ((csd->gt_shm_ctime.ctime != buf->mesg.db_ipcs.gt_shm_ctime) && (INVALID_SHMID != buf->mesg.db_ipcs.shmid)))
				{	/* Requested shmid/semid matches with current fields, but there's an inconsistency between the
					 * sem/shm ctimes. Given that semids/shmids can be reused, this does not confirm the request refers
					 * to the same sem/shm instance, so reject the update as inconsistent.
					 */
					send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
						RTS_ERROR_LITERAL("Server"), process_id,
						buf->pid, buf->code, buf->mesg.id, ERR_TEXT, 2,
						RTS_ERROR_LITERAL("Requested IPC state does not match existing database header IPC state."));
					return FALSE;
				}
			} else if (csd->semid != buf->mesg.db_ipcs.semid)
			{	/* If the previous semid is not INVALID_SEMID and does not match the requested semid, reject the update as inconsistent,
				 * with the exception of the previous semid no longer existing.
				 */
				semval = semctl(csd->semid, 0, GETVAL);
				if ((-1 == semval)
						&& !((WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION)) && (8 == gtm_white_box_test_case_count)))
					return TRUE;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id,
					buf->pid, buf->code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Requested IPC state does not match existing database header IPC state."));
				return FALSE;
			}
		} else
		{	/* Check for items 2c and 2d in the "Verify the fields to update make sense" list now that we know the current semid is INVALID_SEMID. */
			semarg.buf = &semctl_buf;
			semval = semctl(buf->mesg.db_ipcs.semid, 0, IPC_STAT, semarg);
			if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (9 == gtm_white_box_test_case_count) : 
					(-1 == semval))
			{
				buf->code = (-1 == semval) ? errno : EINVAL;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_GTMSECSHRSEMGET, 1, buf->code);
				return FALSE;
			}
			semval = semctl(buf->mesg.db_ipcs.semid, 0, GETVAL);
			if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (10 == gtm_white_box_test_case_count) : ((1 < semval) || (-1 == semval)))
			{
				buf->code = (-1 == semval) ? errno : EINVAL;
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(3) ERR_GTMSECSHRSEMGET, 1, buf->code);
				return FALSE;
			} else if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (11 == gtm_white_box_test_case_count) :
				(semctl_buf.sem_ctime != buf->mesg.db_ipcs.gt_sem_ctime))
			{	/* Failed to successfully validate the requested sem_ctime against kernel IPC state. This means
				 * the requested semid may have been reused or the request contains stale/inconsistent semaphore information,
				 * so reject the update.
				 */
				send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
					RTS_ERROR_LITERAL("Server"), process_id,
					buf->pid, buf->code, buf->mesg.id, ERR_TEXT, 2,
					RTS_ERROR_LITERAL("Requested IPC state inconsistent with kernel semaphore state."));
				return FALSE;
			} else
			{	/* Successfully queried new semid value, and verified its value as within expected bounds as suggested by 2c.
				 *
				 * Now do similar checks for shmid as indicated in item 2d, if it exists. If it doesn't exist, allow function to return true
				 * as this case is acceptable as cases where only the semaphore is set as indicated in the comment prior to this function call.
				 */
				if (INVALID_SHMID != buf->mesg.db_ipcs.shmid)
				{	/* New shmid exists, perform necessary checks. */
					shmval = (shmctl(buf->mesg.db_ipcs.shmid, IPC_STAT, &temp_shmctl_buf)) ? errno : buf->code;
					if (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) ? (12 == gtm_white_box_test_case_count) :
							(-1 == shmval))
					{
						send_msg_csa(CSA_ARG(NULL) VARLSTCNT(13) ERR_GTMSECSHRSRVFID, 6,
							RTS_ERROR_LITERAL("Server"), process_id, buf->pid, save_code, buf->mesg.id, ERR_TEXT, 2,
							RTS_ERROR_LITERAL("Unable to get shared memory statistics"), buf->code);
						return FALSE;
					}
					nattch = (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) && (13 == gtm_white_box_test_case_count)) ?
						2 : (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) && (14 == gtm_white_box_test_case_count)) ?
						1 : temp_shmctl_buf.shm_nattch;
					shm_ctime = (WBTEST_ENABLED(WBTEST_SECSHR_FIELD_VALIDATION) && (14 == gtm_white_box_test_case_count)) ?
						(buf->mesg.db_ipcs.gt_shm_ctime + 1) : temp_shmctl_buf.shm_ctime;
					if (1 < nattch)
					{
						send_msg_csa(CSA_ARG(NULL) VARLSTCNT(4) ERR_GTMSECSHRSHMCONCPROC, 2,
							buf->mesg.id, nattch);
						buf->code = EBUSY;
						return FALSE;
					} else if (shm_ctime != buf->mesg.db_ipcs.gt_shm_ctime)
					{	/* Failed to succesfully validate the requested shm_ctime against kernel IPC state. This means
						 * the requested shmid may have been reused or the request contains stale/inconsistent shm information,
						 * so reject the update.
						 */
						send_msg_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_GTMSECSHRSRVFID, 6,
							RTS_ERROR_LITERAL("Server"), process_id,
							buf->pid, buf->code, buf->mesg.id, ERR_TEXT, 2,
							RTS_ERROR_LITERAL("Requested IPC state inconsistent with kernel shared memory state."));
						return FALSE;
					}

				}
			}
		}
	}
	return TRUE;
}

#ifdef DEBUG
void wb_secshr_force_field_check_fail(sgmnt_data_ptr_t csd, gtmsecshr_mesg *buf, int case_count)
{	/* Do a switch-case, conditioned on the gtm_white_box_test_case_count to trigger 
	 * each of the IPC field checks to fail once.
	 */
	switch (case_count)
	{
		case 1:
		{	/* This case corresponds with check related to item 1c.
			 *
			 * Set current db header fields to be inconsistent with a closed database to trigger the
			 * "Header indicates database file is corrupt" error check.
			 */
			csd->semid = INVALID_SEMID;
			csd->shmid = 12345;	/* Just set to an arbitrary non-INVALID_SHMID value. */
			csd->gt_sem_ctime.ctime = csd->gt_shm_ctime.ctime = 1;
			break;
		}
		case 2:
		{	/* This case corresponds with check related to item 1c.
			 * 
			 * Set current db header fields to be consistent with a closed database to trigger the db "already closed" check.
			 */
			csd->semid = INVALID_SEMID;
			csd->shmid = INVALID_SHMID;
			csd->gt_sem_ctime.ctime = csd->gt_shm_ctime.ctime = 0;
			break;
		}
		case 3:
		{	/* This case coresponds with check related to item 1d. */
			csd->semid = -12345;	/* Just set to an arbitrary non-INVALID_SEMID value that will return -1 from semctl. */
			break;
		}
		case 4:
		{	/* This case corresponds with check related to item 1e. */
			csd->semid = csd->shmid = -12345; /* Just set to an arbitrary non-INVALID_SEMID/SHMID value. */
			break;
		}
		case 5:
		{	/* This case corresponds with check related to item 1e. */
			csd->semid = csd->shmid = -12345; /* Just set to an arbitrary non-INVALID_SEMID/SHMID value. */
			break;
		}
		case 6:
		{	/* This case corresponds with check related to item 2b.
			 *
			 * Set current db header fields to match the requested fields to trigger a db "already open" check.
			 */
			csd->semid = buf->mesg.db_ipcs.semid;
			buf->mesg.db_ipcs.shmid = INVALID_SHMID;
			csd->gt_sem_ctime.ctime = buf->mesg.db_ipcs.gt_sem_ctime;
			break;
		}
		case 7:
		{	/* This case corresponds with check related to item 2b. */
			csd->semid = buf->mesg.db_ipcs.semid;
			buf->mesg.db_ipcs.shmid = INVALID_SHMID;
			/* Set current and new sem ctime's to different values to trigger the inconsistent IPC state check. */
			csd->gt_sem_ctime.ctime = 1;
			buf->mesg.db_ipcs.gt_sem_ctime = 2;
			break;
		}
		case 8:
		{	/* This case corresponds with check related to item 2b.
			 *
			 * Just set current db header semid to an arbitrary non-INVALID_SEMID value that does not match new
			 * semid (-12345) to trigger inconsistent IPC state check.
			 */
			csd->semid = -54321;
			break;
		}
		case 9:
		{	/* This case corresponds with check related to item 2c.
			 *
			 * Note: All checks corresponding to items 2c - 2d require the current semid to be INVALID_SEMID.
			 * so the cases below mostly consist of setting csd->semid to INVALID_SEMID and the requested shmid
			 * to a non-INVALID_SHMID value for checks corresponding to item 2d. For both 2c and 2d, the bulk of
			 * the remaining "check triggering" code makes use of wb test case count logic in validate_ipcs_fields.
			 * The code below exists just to force validate_ipc_fields to get to the checks corresponding to 2c - 2d.
			 */
			csd->semid = INVALID_SEMID;
			break;
		}
		case 10:
		{	/* This case corresponds with check related to item 2c. */
			csd->semid = INVALID_SEMID;
			break;
		}
		case 11:
		{	/* This case corresponds with check related to item 2c. */
			csd->semid = INVALID_SEMID;
			break;
		}
		case 12:
		{	/* This case corresponds with check related to item 2d. */
			csd->semid = INVALID_SEMID;
			buf->mesg.db_ipcs.shmid = -12345;	/* Force to an arbitrary non-INVALID_SHMID value which should cause shmctl() to fail. */
			break;
		}
		case 13:
		{	/* This case corresponds with check related to item 2d. */
			csd->semid = INVALID_SEMID;
			buf->mesg.db_ipcs.shmid = -12345;
			break;
		}
		case 14:
		{	/* This case corresponds with check related to item 2d. */
			csd->semid = INVALID_SEMID;
			buf->mesg.db_ipcs.shmid = -12345;
			break;
		}
		default:
		{
			break;
		}
	}
}
#endif

#ifdef __MVS__
boolean_t gtm_tag_error(char *filename, int realtag, int desiredtag)
{
	char *errmsg;

	errmsg = STRERROR(errno);
	send_msg_csa(CSA_ARG(NULL) VARLSTCNT(10) ERR_BADTAG, 4, LEN_AND_STR(filename),
		realtag, desiredtag, ERR_TEXT, 2, RTS_ERROR_STRING(errmsg));
	return FALSE;
}
#endif
