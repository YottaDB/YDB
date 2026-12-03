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

#ifndef TPNOTACID_CHK_INLINE_INCLUDED
#define TPNOTACID_CHK_INLINE_INCLUDED

#include "mdef.h"
#include "gdsroot.h"
#include "gtm_common_defs.h"
#include "gdsbt.h"
#include "gtm_fcntl.h"	/* Needed for AIX's silly open to open64 translations */
#include "gdsfhead.h"
#include "filestruct.h"
#include "stringpool.h"
#include "rtnhdr.h"
#include "stack_frame.h"
#include "getzposition.h"
#include "send_msg.h"
#include "iotimer.h"
#include "mvalconv.h"
#include "min_max.h"
#include "gt_timer.h"
#include "gtmio.h"
#include "deferred_events.h"
#include "deferred_events_queue.h"
#include "tp_timeout.h"
#include "tp_frame.h"
#ifdef DEBUG
#include "change_reg.h"
#include "gtm_ctype.h"
#include "have_crit.h"		/* for the TPNOTACID_CHECK macro */
#endif

#define IS_TP_AND_FINAL_RETRY  (dollar_tlevel && (CDB_STAGNATE <= t_tries))
#define TPNOTACID_DEFAULT_TIME	300	/* default (in milliseconds) for tpnotacidtime */
#define TPNOTACID_MAX_TIME	10000	/* maximum (in milliseconds) for tpnotacidtime */
#define TPTIMEOUT_DEFAULT_TIME	30000	/* default (in milliseconds) for dollar_zmaxtptime */
#define TPTIMEOUT_MAX_TIME	300000	/* maximum (in milliseconds) for dollar_zmaxtptime */
#define TPTIME_DEF_INTVL	2	/* default zmaxtptime intervals */
#define TPTIME_MAX_INTVL	10	/* maximum zmaxtptime intervals */
#define TPNOTACID_DEF_MAX_TRIES	16	/* default TPNOTACID tries */
#define TPNOTACID_LIM_MAX_TRIES	5000	/* limit on TPNOTACID tries */
#define TP_TIMER_ID (TID)&tp_start_timer/* TODO: move to tp_timeout.h */

GBLREF	boolean_t	mupip_jnl_recover, tp_timeout_set_xfer;
GBLREF	tp_region	*tp_reg_list;
GBLREF	uint4		dollar_tlevel, dollar_trestart;
GBLREF	unsigned char	*tpstackbase;
GBLREF	unsigned int	t_tries;

#define	TAB_TPNOTACID_TYPE(A, B)	A,
enum tpnotacid_type
{
#	include "tab_tpnotacid_type.h"
	tpnotacid_type_count
};
#undef TAB_TPNOTACID_TYPE

#define	TAB_TPNOTACID_TYPE(A, B)	B,
static const char *tpnotacid_type_str[] =
{
#	include "tab_tpnotacid_type.h"
};
#undef TAB_TPNOTACID_TYPE

error_def(ERR_TPNOTACID);

#define TP_TIMEOUT_SET_XFER paranoid_tp_set_xfer()

static inline void paranoid_tp_set_xfer()
{
	tp_timeout_set_xfer = xfer_set_handlers(tptimeout, 0, FALSE);
	if (!tp_timeout_set_xfer)
	{	/* if attempt to schedule tptimeout fails, set the associated timer to make last try in 1 msec */
		assert(tp_timeout_set_xfer);					/* expecting schedule to work */
		tp_start_timer(1);
	}
}

#define	TP_REL_CRIT_ALL_REG tp_rel_crit_all_reg()

static inline void tp_rel_crit_all_reg()
{
	sgmnt_addrs	*csa;
	tp_region	*tr;

	for (tr = tp_reg_list;  NULL != tr;  tr = tr->fPtr)
	{
		assert(tr->reg->open);
		if (!tr->reg->open)
			continue;
		csa = (sgmnt_addrs *)&FILE_INFO(tr->reg)->s_addrs;
		assert(!csa->hold_onto_crit);
		if (csa->now_crit)
			rel_crit(tr->reg);
	}
	assert(!have_crit(CRIT_HAVE_ANY_REG));
}

#define TP_FINAL_RETRY_DECREMENT_T_TRIES_IF_OK									\
MBSTART {													\
	GBLREF	boolean_t	mupip_jnl_recover;								\
														\
	assert(dollar_tlevel);											\
	assert(CDB_STAGNATE == t_tries);									\
	/* mupip_jnl_recovery operates with t_tries=CDB_STAGNATE so we should not adjust t_tries		\
	 * In that case, because we have standalone access, we don't expect anyone else to interfere with us 	\
	 * and cause a restart, but if they do, the TPNOTACID_CHECK (below) gives a TPNOTACID message.		\
	 */													\
	if (!mupip_jnl_recover)											\
	{													\
		assert((int4)dollar_trestart >= TREF(tp_restart_dont_counts));					\
		t_tries = CDB_STAGNATE - 1;									\
		DEBUG_ONLY(if (0 == TREF(tp_restart_dont_counts)))						\
			DEBUG_ONLY((TREF(tp_restart_dont_counts))++);	/* can live with one too many */	\
		DEBUG_ONLY(if (0 < TREF(tp_restart_dont_counts)))						\
			DEBUG_ONLY((TREF(tp_restart_dont_counts)) = -(TREF(tp_restart_dont_counts)));		\
	}													\
} MBEND

#define GET_MASTER_TSTART(RES) get_master_tstart(RES)
/* picks up the master TSTART  restart_pc/routine from from tp_frame structure in the tp stack
 * fills input mstr result to an available, zposition otherwise with "-"
 * uses a single TREF mstr, but that's OK because there can be only one most recent TSTART
 */
static inline void get_master_tstart(mstr *result)
{
	tp_frame	*tf_ptr;
	unsigned char	*out;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(dollar_tlevel && (NULL != tpstackbase));
	tf_ptr = (tp_frame *)(tpstackbase - sizeof(tp_frame));
	assert(NULL != tf_ptr);
	out = (unsigned char *)&TREF(tstart_buff);
	if (ADDR_IN_CODE(tf_ptr->restart_pc, tf_ptr->rvector))		/* if success return, then format entryref */
		out = symb_line(tf_ptr->restart_pc, (unsigned char *)&TREF(tstart_buff), MAX_ENTRYREF_LEN, NULL, tf_ptr->rvector);
	if ((unsigned char *)&TREF(tstart_buff) < out)
	{	/* symb_line found a location */
		result->addr = (char*)&TREF(tstart_buff);
		result->len = INTCAST(out - (unsigned char *)&TREF(tstart_buff));
	} else
	{	/* no position available */
		result->addr = (char *)"-";
		result->len = STR_LIT_LEN("-");
	}
	return;
}

#define GET_TS_POSITION(RES) get_tstart_zpos(RES)
/* picks up the most recent TSTART  mpc/routine from from ts_pos structure at the base of the tp stack
 * fills input mstr result to an available, zposition otherwise with "-"
 * uses a single TREF mstr, but that's OK because there can be only one most recent TSTART
 */
static inline void get_tstart_zpos(mstr *result)
{
	ts_pos		*ts_pos_ptr;
	unsigned char	*out;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(dollar_tlevel && (NULL != tpstackbase));
	ts_pos_ptr = (ts_pos *)(tpstackbase);
	assert(NULL != ts_pos_ptr);
	out = (unsigned char *)&TREF(tspos_buff);
	if (ADDR_IN_CODE(ts_pos_ptr->mpc, ts_pos_ptr->rvector))		/* if success return, then format entryref */
		out = symb_line(ts_pos_ptr->mpc, (unsigned char *)&TREF(tspos_buff), MAX_ENTRYREF_LEN, NULL, ts_pos_ptr->rvector);
	if ((unsigned char *)&TREF(tspos_buff) < out)
	{	/* symb_line found a location */
		result->addr = (char*)&TREF(tspos_buff);
		result->len = INTCAST(out - (unsigned char *)&TREF(tspos_buff));
	} else
	{	/* no position available */
		result->addr = (char *)"-";
		result->len = STR_LIT_LEN("-");
	}
	return;
}

STATICDEF	int4	nag;

#define	TPNOTACID_CHECK(CALLER_STR) if (dollar_tlevel) tpnotacid_check(CALLER_STR);

static inline void tpnotacid_check(enum tpnotacid_type caller_str)
{
	int4		time;
	mstr		tspos_pos, tstrt_pos;
	mval		zpos;
	uint4		cslen;
#	ifdef DEBUG
	const char	*cptr;
	uint4		ccnt;
#	endif
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	DEBUG_ONLY(zpos.str.addr = NULL);
	assert(dollar_tlevel);
	assert((0 != (TREF(tp_deadline)).at_usec) || (0 != (TREF(tp_deadline)).at_sec));
	if (!dollar_trestart && TREF(tpnotacidtries))
		return;									/* 1st try gets pass except under "audit" */
	if (CDB_STAGNATE <= t_tries)
	{	/* release held DB crit(s) first */
		TP_REL_CRIT_ALL_REG;
		TP_FINAL_RETRY_DECREMENT_T_TRIES_IF_OK;
	} else if (TREF(tpnotacidtries))
		return;
	if (!nag)
		nag = (TREF(tpnotacidtries) - CDB_STAGNATE) / 3;
	cslen = strlen(tpnotacid_type_str[caller_str]);
#	ifdef DEBUG
	for (cptr = tpnotacid_type_str[caller_str], ccnt = cslen - 1; 0 < ccnt; cptr++, ccnt--)
		assert(ISPRINT_ASCII(*cptr));
#	endif
	switch (caller_str)
	{
	case FORMATTIMESTR:
	case HANGTIMESTR:
	case JOBTIMESTR:
	case LOCKTIMESTR:
	case OPENTIMESTR:
	case READTIMESTR:
	case ZALLOCTIMESTR:
		time = TREF(tpnotacidtime);
		break;
	case DIRECTMODESTR:
	case EXCALLSTR:
	case LOCKGCINTP:
	case ZEDITSTR:
	case ZSYSTEMSTR:
	case NOTPNOTACID:								/* valid though time is no matter */
		time = 0;
		break;
	default:
		assert(NOTPNOTACID == caller_str);					/* indicating assert reason */
		return;									/* safe if pro */
	}
	GET_MASTER_TSTART(&tstrt_pos);
	GET_TS_POSITION(&tspos_pos);
	getzposition(&zpos);
	assert((CDB_STAGNATE < TREF(tpnotacidtries)) || (0 == TREF(tpnotacidtries)));
	if (!TREF(tpnotacidtries) || (dollar_trestart > TREF(tpnotacidtries)))
	{	/* audit or hard limit*/
		assert(zpos.str.addr);
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(15) MAKE_MSG_ERROR(ERR_TPNOTACID), 13,
			cslen, tpnotacid_type_str[caller_str], RTS_ERROR_MSTR(&zpos.str), dollar_trestart, TREF(tpnotacidtries),
			time, RTS_ERROR_MSTR(&tstrt_pos), RTS_ERROR_MSTR(&tspos_pos), RTS_ERROR_MSTR(&(TREF(logtag_value))));
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(15) MAKE_MSG_ERROR(ERR_TPNOTACID), 13,
			cslen, tpnotacid_type_str[caller_str], RTS_ERROR_MSTR(&zpos.str), dollar_trestart, TREF(tpnotacidtries),
			time, RTS_ERROR_MSTR(&tstrt_pos), RTS_ERROR_MSTR(&tspos_pos), RTS_ERROR_MSTR(&(TREF(logtag_value))));
		assert(FALSE);
	}
	assert((CDB_STAGNATE < TREF(tpnotacidtries)) && (0 != TREF(tpnotacidtries)));
	if ((CDB_STAGNATE == dollar_trestart) || (nag == dollar_trestart) || ((2 * nag) == dollar_trestart))	/* nag at thirds */
		send_msg_csa(CSA_ARG(NULL) VARLSTCNT(15) ERR_TPNOTACID, 13,
			cslen, tpnotacid_type_str[caller_str], RTS_ERROR_MSTR(&zpos.str), dollar_trestart, TREF(tpnotacidtries),
			time, RTS_ERROR_MSTR(&tstrt_pos), RTS_ERROR_MSTR(&tspos_pos), RTS_ERROR_MSTR(&(TREF(logtag_value))));
}

#define TPTIMEOUT_CHECK_EXPIRY if (dollar_tlevel) tptimeout_check_expiry();

static inline void tptimeout_check_expiry(void)
{
	ABS_TIME	now;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(dollar_tlevel);
	if ((0 != (TREF(tp_deadline)).at_usec) || (0 != (TREF(tp_deadline)).at_sec))
	{	/* deadline already established - check if transaction exceeded it */
		sys_get_curr_time_coarse(&now);					/* coarse monotonic clock 1-4 ms accuracy: Linux */
		if (0 <= abs_time_comp(&now, &TREF(tp_deadline)))
		{	/* passed deadline */
			TREF(tptime_intervals_left) = 0;
			TP_TIMEOUT_SET_XFER;
		}
	} else
	{	/* relying on being not too long into the transaction, approximate deadline so as not to burden every TSTART */
		sys_get_curr_time_coarse(&TREF(tp_deadline));
		add_int_to_abs_time(&TREF(tp_deadline), TREF(dollar_zmaxtptime), &(TREF(tp_deadline)));	/* $ZMAXTPTIME millisecs */
	}
}

#define MV_FORCE_MSTIMEOUT(TMV, TMS, NOTACID) mv_force_mstimeout(TMV, TMS, NOTACID)

static inline void mv_force_mstimeout(mval* tmv, int4* tms, enum tpnotacid_type notacid)
{
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	if (dollar_tlevel)
		TPTIMEOUT_CHECK_EXPIRY;
	MV_FORCE_NUM(tmv);
	if (NO_M_TIMEOUT == tmv->m[1])
		*tms = NO_M_TIMEOUT;
	else
	{
		assert(MV_BIAS == MILLISECS_IN_SEC);	/* if formats change scale may need attention */
		/* negative becomes 0 larger than MAXPOSINT4 caps to MAXPOSINT4 */
		if (tmv->mvtype & MV_INT)
			*tms = tmv->m[1];
		else
		{
			tmv->e += 3;		/* for non-ints, bump exponent to get millisecs from MV_FORCE_INT */
			*tms = MIN(MAXPOSINT4, MV_FORCE_INT(tmv));
			tmv->e -= 3;		/* we messed with the exponent, so restore it to its original value */
		}
		if (0 > *tms)
			*tms = 0;
	}
	if ((TREF(tpnotacidtime) < *tms) && (NOTPNOTACID != notacid))	/* no TPNOTACID for ZTIMEOUT */
		TPNOTACID_CHECK(notacid);
}

#endif /* TPNOTACID_CHK_INLINE_INCLUDED */
