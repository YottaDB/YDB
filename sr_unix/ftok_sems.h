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

#ifndef FTOK_SEMS_INCLUDED
#define FTOK_SEMS_INCLUDED

#include "gtm_semutils.h"

#define	DECR_CNT_FALSE		FALSE
#define	DECR_CNT_TRUE		TRUE
#define	DECR_CNT_SAFE		2

/*
 * Historically GT.M created FTOK semaphore sets with mode 0777
 * so that they were readable & writable by all processes.
 * To enhance security, GT.M now creates the FTOK semaphore sets
 * with a mode based on that of the underlying database file.
 *
 * Since FTOK semaphore sets are potentially shared amongst multiple
 * processes accessing the same database, a process may encounter
 * and use an existing FTOK semaphore set rather than creating one
 * itself.  GT.M allows a process encountering such an existing
 * semaphore set to apply a number of checks before accepting it
 * for use.  The check applied depends on the setting of the
 * gtm_ftok_mode environmant variable, which may specify
 * more permissive, or more restrictive rules as indicated
 * by the comments on the enum values below.  If gtm_ftok_mode
 * is not set, the default FTOK_SEM_LEGACY is assumed.
 *
 * The only requirement imposed by FTOK_SEM_LEGACY is that
 * the FTOK semaphore set in question allows the current
 * process both read & write access.  This differs from
 * FTOK_SEM_FULL_LEGACY which mimics the historical behavior
 * of GT.M by accepting any FTOK semaphore set encountered.
 * Use FTOK_SEM_FULL_LEGACY mode with caution & in secure
 * environments only.
 *
 * Using settings more strict than FTOK_SEM_LEGACY may
 * cause access problems if the effective user ids (euid)
 * and group ids (egid) of the processes requring database access
 * are not coordinated with the setting chosen.
 */
typedef enum
{
	FTOK_SEM_EXACT,			/* must have r/w, user & group must match */
	FTOK_SEM_USER_OR_INGROUP,	/* must have r/w, user or group must match */
	FTOK_SEM_EXACT_USER,		/* must have r/w, user must match */
	FTOK_SEM_INGROUP,		/* must have r/w, group must match */
	FTOK_SEM_LEGACY,		/* must have r/w */
	FTOK_SEM_FULL_LEGACY,		/* no explicit checks beyond existence */
} gtm_ftok_mode_type;

boolean_t ftok_sem_sanity_check(int semid, gtm_ftok_mode_type gtm_ftok_mode, char *errbuf,
	int errbuf_len, boolean_t *no_sem);
boolean_t ftok_sem_get2(gd_region *reg, boolean_t *stacktrace_time, boolean_t *timedout, semwait_status_t *retstat,
	boolean_t *bypass, boolean_t *ftok_counter_halted, boolean_t incr_cnt, int perm, int user_id, int group_id);
boolean_t ftok_sem_get(gd_region *reg, boolean_t incr_cnt, int project_id, boolean_t immediate,
       boolean_t *ftok_counter_halted);
boolean_t ftok_sem_get_common(gd_region *reg, boolean_t incr_cnt, int project_id, boolean_t immediate, boolean_t *stacktrace_time,
	boolean_t *timedout, semwait_status_t *retstat, boolean_t *bypass, boolean_t *ftok_counter_halted,
	int use_perm, int use_uid, int use_gid);
boolean_t ftok_sem_lock(gd_region *reg, boolean_t immediate);
boolean_t ftok_sem_release(gd_region *reg, boolean_t decr_cnt, boolean_t immediate);

#define MAX_SEMGET_RETRIES		100

#endif /* FTOK_SEMS_INCLUDED */
