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

#include "gtm_ipc.h"
#include "gtm_unistd.h"
#include "gtm_string.h"
#include "gtm_stdlib.h"
#include "gtm_fcntl.h"
#include "gtm_stdio.h"
#include "gtm_stat.h"
#include "gtm_signal.h" /* for kill(), SIGTERM, SIGQUIT */

#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/time.h>
#include <errno.h>

#include "gtm_sem.h"
#include "gdsroot.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsblk.h"
#include "gdsfhead.h"
#include "filestruct.h"
#include "gtm_c_stack_trace.h"
#include "eintr_wrapper_semop.h"
#include "eintr_wrappers.h"
#include "mu_rndwn_file.h"
#include "error.h"
#include "io.h"
#include "gt_timer.h"
#include "iosp.h"
#include "gtmio.h"
#include "gtmimagename.h"
#include "do_semop.h"
#include "ipcrmid.h"
#include "gtmmsg.h"
#include "util.h"
#include "semwt2long_handler.h"
#include "repl_sem.h"
#include "jnl.h"
#include "repl_msg.h"
#include "gtmsource.h"
#include "gtmrecv.h"
#include "gtm_semutils.h"
#include "ftok_sems.h"
#include "wbox_test_init.h"
#include "gtm_permissions.h"

GBLREF	gd_region		*ftok_sem_reg;

error_def(ERR_CRITSEMFAIL);
error_def(ERR_FTOKERR);
error_def(ERR_MAXSEMGETRETRY);
error_def(ERR_SEMWT2LONG);
error_def(ERR_FTOKERR);

#define	MAX_SEM_DSE_WT	(MILLISECS_IN_SEC * (30 / 2)) /* Actually 30 seconds before giving up - two semops with 15 second */
#define	MAX_SEM_WT	(MILLISECS_IN_SEC * (60 / 2)) /* Actually 60 seconds before giving up - two semops with 30 second */

/* If running in-house we want to debug live semop hangs. So, we will be continuing to hang until we get a successful semop with
 * stack traces taken every MAX_SEM_DSE_WT/MAX_SEM_WT seconds.
 */
#define MAX_SEMOP_TRYCNT	2	/* effective wait time - 30 seconds for DSE and 1 minute for other images */
#define MAX_SEMOP_DBG_TRYCNT	604800	/* effective wait time - 3.5 days for DSE and 1 week for other images */

#define	OLD_VERSION_SEM_PER_SET 2

#define ISSUE_CRITSEMFAIL_AND_RETURN(REG, FAILED_OP, ERRNO)									\
{																\
	gtm_putmsg_csa(CSA_ARG(REG2CSA(REG)) VARLSTCNT(4) ERR_CRITSEMFAIL, 2, DB_LEN_STR(REG));					\
	gtm_putmsg_csa(CSA_ARG(REG2CSA(REG)) VARLSTCNT(8) ERR_SYSCALL, 5, RTS_ERROR_LITERAL(FAILED_OP), CALLFROM, ERRNO);	\
	return FALSE;														\
}

#define CANCEL_TIMER_AND_RETURN_SUCCESS(REG)										\
{															\
	cancel_timer((TID)semwt2long_handler);										\
	RETURN_SUCCESS(REG);												\
}

#define RETURN_SUCCESS(REG)												\
{															\
	ftok_sem_reg = REG;												\
	udi->grabbed_ftok_sem = TRUE;											\
	return TRUE;													\
}


/**
 * @brief Given an ftok id, retrieve the semaphore set and do sanity checks on it.
 *
 * Historically GT.M has relied on Unix access permissions in accordance to the
 * philosophy outlined in the "GT.M Programmer's Guide" & "The GT.M Administration
 * and Operations Guide".  This is in line with the Unix philosophy and other
 * access practices on Unix/Linux systems.  This function implements additional
 * checking above what the system permissions allow by adding a new enviornment variable,
 * "gtm_ftok_mode", as described below.  To continue using
 * the historical Unix philosophy checks, set the gtm_ftok_mode environment
 * variable to 5.
 *
 * Sanity checks are implemented in two stages.
 *
 * First of all, we must have both read & write permission on the ftok semaphore set,
 * regardless of any additional checks specifiec by gtm_ftok_mode.
 *
 * If that bar is passed, we apply the following additional checks
 * depending on the value of gtm_ftok_mode:
 *
 *	FTOK_SEM_EXACT (0)
 *		The semaphore set must be owned by our effective uid AND grouped into
 *		one of our member groups, or our effective gid.
 *
 *	FTOK_SEM_USER_OR_INGROUP (1)
 *		The semaphore set must be owned by our effective uid OR grouped into
 *		one of our member groups or our effective gid.
 *
 *	FTOK_SEM_EXACT_USER (2)
 *		The semaphore set must be owned by our effective uid.
 *
 *	FTOK_SEM_INGROUP (3)
 *		The semaphore set must be grouped into one of our member groups or our effective gid.
 *
 *	FTOK_SEM_LEGACY (4)
 *		No ownership or groupership checks on the semaphore set are made.
 *		This is essentially the historical pre V72002 Unix-mode of operation,
 *		except that read & write checks are still done.
 *
 *	FTOK_SEM_FULL_LEGACY (5)
 *		This is the historical pre V72002 mode with no checks,
 *		other than existence, on an existing semaphore set.
 *
 * If the semaphore is gone by the time we try to check it, we set no_sem = TRUE
 * and return TRUE for sanity.
 *
 * @param semid The semaphore set being checked
 * @param gtm_ftok_mode The value from the gtm_ftok_mode environment variable
 * @param errbuf An buffer into which to write any error message
 * @param errbuf_len The size of the error buffer
 * @param no_sem The requested semaphore does not exist or has been removed
 * @param use_key True if the ftok parameter is an ftok key, false if it is a semid
 *
 * @return FALSE on failure TRUE on success
 */
boolean_t ftok_sem_sanity_check(int semid, gtm_ftok_mode_type gtm_ftok_mode, char *errbuf, int errbuf_len,
	boolean_t *no_sem)
{
	int res;
	gid_t my_groups[NGROUPS_MAX + 1];	/* +1 for current getegid() */
	int my_group_cnt;
	uid_t my_euid;
	gid_t my_egid;
	int i;
	int have_rw;
	int in_my_groups;
	int save_errno;

	union semun seminfo;
	struct semid_ds sem_stat;
	struct ipc_perm sem_perm;

	/* Short circuit:  If we are in FTOK_SEM_FULL_LEGACY mode,
	 * we skip the, somewhat expensive, checks we do in other modes
	 */
	if (FTOK_SEM_FULL_LEGACY == gtm_ftok_mode)
		return TRUE;

	*no_sem = FALSE;
	errbuf[0] = '\0';	/* hygiene */

	/* Get information about us:
	 *
	 *  We want the ids of all groups we are a member of as well as our
	 *  current effective group id
	 *
	 */
	res = getgroups(NGROUPS_MAX, my_groups);
	if (0 > res)
	{
		save_errno = errno;
		snprintf(errbuf, errbuf_len, "Can't enumerate groups for ftok check: %d", save_errno);
		return FALSE;
	}

	/* Add our effective gid to the list (probably already there, but dups are ok) */
	my_egid = getegid();
	my_groups[res] = my_egid;
	my_group_cnt = res + 1;

	my_euid = geteuid();

	/* Get information about the semaphore.  This includes its permissions, ownership & groupership */

	seminfo.buf = &sem_stat;
	res = semctl(semid, 0, IPC_STAT, seminfo);
	if (res < 0)
	{
		save_errno = errno;
		if (EACCES == save_errno)
			snprintf(errbuf, errbuf_len,
				"Insufficent permissions to query semaphore set for ftok semid %d: EACCES", semid);
		else if (EIDRM == save_errno)	/* Vanished before we could check */
		{
			*no_sem = TRUE;
			return TRUE;
		}
		else if (EINVAL == save_errno)	/* (probably also) vanished before we could check */
		{
			*no_sem = TRUE;
			return TRUE;
		}
		else
			snprintf(errbuf, errbuf_len, "Cannot query semaphore set for ftok semid %d: %d", semid, save_errno);
		return FALSE;
	}

	/* We should now have all the information we need to do our checks */

	sem_perm = sem_stat.sem_perm;

	/*
	 * Before even checking gtm_ftok_mode, if we can't read & write the semaphore it's a no-go
	 */
	have_rw = 0;
	in_my_groups = 0;

	for(i = 0; i < my_group_cnt; i++)		/* Are we in its groupership? */
		if (my_groups[i] == sem_perm.gid)
		{
			in_my_groups = 1;
			break;
		}

	if (sem_perm.uid == my_euid)			/* Do we (effectively) own it? */
	{
		if (sem_perm.mode & 0600)
			have_rw = 1;
	}
	else if (in_my_groups)				/* we don't own it, but it's in our group(s) */
	{
		if (sem_perm.mode & 0060)
			have_rw = 1;
	}
	else				/* we don't own it, we're not in its group, check other */
	{
		if (sem_perm.mode & 0006)
			have_rw = 1;
	}

	if (!have_rw)
	{
		snprintf(errbuf, errbuf_len,
			"Missing read or write access to ftok semaphore id %d: owner %d group %d mode %03o",
			semid, sem_perm.uid, sem_perm.gid, sem_perm.mode);
		return FALSE;
	}

	/*
	 * We have basic read/write permission, now apply the gtm_ftok_mode checks
	 */

	if (FTOK_SEM_LEGACY == gtm_ftok_mode)		/* no additional checks */
		return TRUE;

	/* Must be owned by us and grouped with us */
	if ((FTOK_SEM_EXACT == gtm_ftok_mode) && ((sem_perm.uid != my_euid) || (!in_my_groups)))
	{
		snprintf(errbuf, errbuf_len,
			"Ftok semaphore set id %d owner/group uid %d gid %d not uid %d gid [in mygroups]",
			semid, sem_perm.uid, sem_perm.gid, my_euid);
		return FALSE;
	}
	else if ((FTOK_SEM_USER_OR_INGROUP == gtm_ftok_mode) && ((sem_perm.uid != my_euid) && (!in_my_groups)))
	{
		/* owned by us OR grouped with us */
		snprintf(errbuf, errbuf_len,
			"Ftok semaphore set id %d owner/group uid %d AND gid %d not uid %d OR gid [in mygroups]",
			semid, sem_perm.uid, sem_perm.gid, my_euid);
		return FALSE;
	}
	else if ((FTOK_SEM_EXACT_USER == gtm_ftok_mode) && (sem_perm.uid != my_euid))	/* must be owned by us */
	{
		snprintf(errbuf, errbuf_len,
			"Ftok semaphore set id %d owned by uid %d not uid %d", semid, sem_perm.uid, my_euid);
		return FALSE;
	}
	else if ((FTOK_SEM_INGROUP == gtm_ftok_mode) && (!in_my_groups))	/* must be grouped with us */
	{
		snprintf(errbuf, errbuf_len, "Ftok semaphore set group gid %d not [in mygroups]", sem_perm.gid);
		return FALSE;
	}

	return TRUE;	/* we made it here, so all is well */
}

boolean_t ftok_sem_get_common(gd_region *reg, boolean_t incr_cnt, int project_id, boolean_t immediate, boolean_t *stacktrace_time,
				boolean_t *timedout, semwait_status_t *retstat, boolean_t *bypass, boolean_t *ftok_counter_halted,
				int use_perm, int use_uid, int use_gid)
{
	int			status = SS_NORMAL, save_errno;
	int			ftok_sopcnt, sem_pid;
	uint4			lcnt;
	unix_db_info		*udi;
	boolean_t		sem_known_removed;
	key_t			ftokid;
	struct sembuf		ftok_sop[3];
	struct stat		stat_buf;
	int			user_id, group_id, stat_res;
	struct perm_diag_data	pdd;
	char			errbuf[1024];
	int			no_sem;
	struct semid_ds		semstat;
	union semun		semarg;
	boolean_t		need_semctl;
	int			perm;

	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	udi = FILE_INFO(reg);

	/* If we have not been passed IPC permissions for our ftok semaphores, compute them now,
	 * from fstat on the region fd */
	if (0 == use_perm)
	{
		if (reg->open && (FD_INVALID != udi->fd))	/* should always be true */
		{
			FSTAT_FILE(udi->fd, &stat_buf, stat_res);
		}
		else						/* but if it isn't */
		{
			STAT_FILE(udi->fn, &stat_buf, stat_res);
		}
		if (-1 == stat_res)
			rts_error_csa(NULL, VARLSTCNT(5) ERR_DBFILERR, 2, DB_LEN_STR(reg), errno);
		/* Setup new group and permissions if indicated by the security rules. */
		if (!gtm_permissions(&stat_buf, &user_id, &group_id, &perm, PERM_IPC, &pdd))
		{
			send_msg_csa(NULL, VARLSTCNT(6 + PERMGENDIAG_ARG_COUNT)
				ERR_PERMGENFAIL, 4, RTS_ERROR_STRING("ipc resources"), RTS_ERROR_STRING(udi->fn),
				PERMGENDIAG_ARGS(pdd));
			rts_error_csa(NULL, VARLSTCNT(6 + PERMGENDIAG_ARG_COUNT)
				ERR_PERMGENFAIL, 4, RTS_ERROR_STRING("ipc resources"), RTS_ERROR_STRING(udi->fn),
				PERMGENDIAG_ARGS(pdd));
		}
	}
	else
	{
		perm = use_perm;
		user_id = use_uid;
		group_id = use_gid;
	}

	assert(!udi->grabbed_ftok_sem && !udi->grabbed_access_sem);
	assert(NULL == ftok_sem_reg);
	if (-1 == (udi->key = FTOK(udi->fn, project_id)))
		RETURN_SEMWAIT_FAILURE(retstat, errno, op_ftok, 0, ERR_FTOKERR, 0);
	/* First try is always IPC_NOWAIT */
	SET_GTM_SOP_ARRAY(ftok_sop, ftok_sopcnt, incr_cnt, (SEM_UNDO | IPC_NOWAIT));
	/* The following loop deals with the possibility that the semaphores can be deleted by someone else AFTER a successful
	 * semget but BEFORE semop locks it, in which case we should retry.
	 */
	*ftok_counter_halted = FALSE;
	sem_known_removed = FALSE;
	for (lcnt = 0; MAX_SEMGET_RETRIES > lcnt; lcnt++)
	{	/* Try to find an existing sem if we haven't already discovered that there isn't one. */
		if (!sem_known_removed
			&& (INVALID_SEMID == (ftokid = udi->ftok_semid = semget(udi->key, FTOK_SEM_PER_ID, 0))))
		{
			save_errno = errno;
			if (ENOENT == save_errno)
				sem_known_removed = TRUE;
			else
				RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semget, 0, ERR_CRITSEMFAIL, 0);
		}

		/*
		 * We have a pre-existing ftok sem.  Sanity check it.  On failure, log an FTOKERR and return
		 * with CRITSEMFAIL.
		 */
		if (!sem_known_removed)
		{
			if (!ftok_sem_sanity_check(udi->ftok_semid, TREF(gtm_ftok_mode), errbuf, sizeof(errbuf), &no_sem))
			{
				send_msg_csa(NULL, VARLSTCNT(8) ERR_FTOKERR, 2, RTS_ERROR_STRING(udi->fn), ERR_TEXT, 2,
					LEN_AND_STR(errbuf));
				/* On some logical level this must be a permission error, or so we say */
				RETURN_SEMWAIT_FAILURE(retstat, EPERM, op_semctl, 0, ERR_CRITSEMFAIL, 0);
			}
			if (no_sem)
				sem_known_removed = TRUE;
		}

		/* If we found there is no sem, create and initialize one. */
		if (sem_known_removed)
		{
			/* Create our ftok semaphore set if needed.  Set the permission from the region.dat file:
			 * 	850b4c38-d95e-4151-bb6e-ca788e6f4e67
			 */
			if (INVALID_SEMID == (ftokid = udi->ftok_semid = semget(udi->key, FTOK_SEM_PER_ID, perm | IPC_CREAT)))
			{
				save_errno = errno;
				RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semget, 0, ERR_CRITSEMFAIL, 0);
			}
			sem_known_removed = FALSE;
			SET_GTM_ID_SEM(ftokid, status); /* Set 3rd semaphore's value to GTM_ID = 43 */
			if (-1 == status)
			{
				save_errno = errno;
				if (SEM_REMOVED(save_errno))
				{	/* start afresh for next iteration of for loop with new semid and initial operations */
					*ftok_counter_halted = FALSE;
					SET_GTM_SOP_ARRAY(ftok_sop, ftok_sopcnt, incr_cnt, (SEM_UNDO | IPC_NOWAIT));
					sem_known_removed = TRUE;
					continue;
				}
				RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semctl, 0, ERR_CRITSEMFAIL, 0);
			}
			/* OK, we have the ftok, and its permission should mirror the .dat (if we created it).  However,
			 * we may need to adjust everything based on the credentials of the current process.
			 * This code mirrors that in several other places like sr_unix/gvcst_init_sysops.c and should
			 * be unified at some point. */
				/* change group and permissions */
				need_semctl = FALSE;
				semarg.buf = &semstat;
				if (-1 == semctl(udi->ftok_semid, 0, IPC_STAT, semarg))
				{
					save_errno = errno;
					RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semctl, 0, ERR_CRITSEMFAIL, 0);
				}
				if ((INVALID_UID != user_id) && (user_id != semstat.sem_perm.uid))
				{
					semstat.sem_perm.uid = user_id;
					need_semctl = TRUE;
				}
				if ((INVALID_GID != group_id) && (group_id != semstat.sem_perm.gid))
				{
					semstat.sem_perm.gid = group_id;
					need_semctl = TRUE;
				}
				if (semstat.sem_perm.mode != perm)
				{
					semstat.sem_perm.mode = perm;
					need_semctl = TRUE;
				}
				if (need_semctl && (-1 == semctl(udi->ftok_semid, 0, IPC_SET, semarg)))
				{
					save_errno = errno;
					RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semctl, 0, ERR_CRITSEMFAIL, 0);
				}
		}
		/* First try is always non-blocking */
		SEMOP(ftokid, ftok_sop, ftok_sopcnt, status, NO_WAIT);
		if (-1 != status)
		{
			udi->counter_ftok_incremented = (FTOK_SOPCNT_NO_INCR_COUNTER != ftok_sopcnt);
			/* Input parameter *bypass could be OK_TO_BYPASS_FALSE or OK_TO_BYPASS_TRUE (for "do_blocking_semop" call).
			 * But if we are returning without going that path, reset "*bypass" to reflect no bypass happened.
			 */
			*bypass = FALSE;
			RETURN_SUCCESS(reg);
		}
		save_errno = errno;
		assert(EINTR != save_errno);
		if (ERANGE == save_errno)
		{	/* We have no access to file header to check so just assume qdbrundown is set in the file header.
			 * If it turns out to be FALSE, after we read the file header, we will issue an error
			 */
			assert(!*ftok_counter_halted);
			*ftok_counter_halted = TRUE;
			ftok_sopcnt = FTOK_SOPCNT_NO_INCR_COUNTER; /* Ignore increment operation */
			lcnt--; /* Do not count this attempt */
			continue;
		}
		if (immediate)
			RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semop, 0, ERR_CRITSEMFAIL, 0);
		if (EAGAIN == save_errno)
		{	/* someone else is holding it */
			if (NO_SEMWAIT_ON_EAGAIN == TREF(dbinit_max_delta_secs))
			{
				sem_pid = semctl(ftokid, DB_CONTROL_SEM, GETPID);
				if (-1 != sem_pid)
					RETURN_SEMWAIT_FAILURE(retstat, 0, op_invalid_sem_syscall, ERR_SEMWT2LONG, 0, sem_pid);
				save_errno = errno; /* fall-through */
			} else if (do_blocking_semop(ftokid, gtm_ftok_sem, stacktrace_time, timedout, retstat, reg, bypass,
						     ftok_counter_halted, incr_cnt))
			{	/* ftok_counter_halted and bypass set by "do_blocking_semop" */
				udi->counter_ftok_incremented = incr_cnt && !(*ftok_counter_halted);
				if (*bypass)
					return TRUE;
				else
					RETURN_SUCCESS(reg);
			} else if (!SEM_REMOVED(retstat->save_errno))
				return FALSE; /* retstat will already have the necessary error information */
			save_errno = retstat->save_errno; /* some other error. Fall-through */
		}
		if (SEM_REMOVED(save_errno))
		{	/* start afresh for next iteration of for loop with new semid and ftok_sopcnt */
			*ftok_counter_halted = FALSE;
			SET_GTM_SOP_ARRAY(ftok_sop, ftok_sopcnt, incr_cnt, (SEM_UNDO | IPC_NOWAIT));
			sem_known_removed = TRUE;
			continue;
		}
		assert(EINTR != save_errno);
		RETURN_SEMWAIT_FAILURE(retstat, save_errno, op_semctl_or_semop, 0, ERR_CRITSEMFAIL, 0);
	}
	assert(FALSE);
	RETURN_SEMWAIT_FAILURE(retstat, 0, op_invalid_sem_syscall, 0, ERR_MAXSEMGETRETRY, 0);
}
