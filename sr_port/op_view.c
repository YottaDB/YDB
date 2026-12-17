/****************************************************************
 *								*
 * Copyright (c) 2001-2023 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2017-2026 YottaDB LLC and/or its subsidiaries. *
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include <stdarg.h>
#include <sys/mman.h>
#ifndef __MUSL
# include <malloc.h>		/* Needed for malloc_trim() in VTK_STPGCOLFREE */
#endif
#ifdef DEBUG
# include "gtm_syslog.h"	/* Needed for white box case in VTK_STORDUMP */
#endif
#include "gtm_string.h"
#include "gtm_stdio.h"

#include "gtmio.h"
#include "io.h"
#include "util.h"
#include "have_crit.h"
#include "gdsroot.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsbgtr.h"
#include "gdsfhead.h"
#include "filestruct.h"
#include "cmd_qlf.h"
#include "collseq.h"
#include "spec_type.h"
#include "error.h"
#include "iosp.h"
#include "jnl.h"
#include "lv_val.h"
#include "view.h"
#include "send_msg.h"
#include "op.h"
#include "change_reg.h"
#include "patcode.h"
#include "mprof.h"
#include "cmidef.h"
#include "gvcmz.h"
#include "testpt.h"
#include "mvalconv.h"
#include "dpgbldir.h"		/* For get_next_gdr() prototype */
#include "ast.h"
#include "wcs_flu.h"
#include "stringpool.h"
#include "gtmdbglvl.h"
#include "gtm_malloc.h"
#include "alias.h"
#include "fullbool.h"
#include "anticipatory_freeze.h"
#include "gvnh_spanreg.h"
#include "targ_alloc.h"
#include "gvcst_protos.h"
#ifdef GTM_TRIGGER
# include "gv_trigger.h"
# include "gtm_trigger.h"
#endif
#include "wbox_test_init.h"
#include "mutex.h"
#include "gtmlink.h"
#ifdef DEBUG
# include "gtmsecshr.h"
#endif
#ifdef AUTORELINK__SUPPORTED
# include "relinkctl.h"
#endif
#include "gtmimagename.h"
#include "cache.h"
#include "set_gbuff_limit.h"	/* Needed for set_gbuff_limit() */
#include "interlock.h"
#include "wcs_backoff.h"
#include "wcs_wt.h"
#include "localvarmonitor.h"
#include "is_file_identical.h"	/* Needed for JNLPOOL_INIT_IF_NEEDED */
#include "break.h"
#include "min_max.h"
#include "gvt_inline.h"
#include "ydb_setenv.h"
#include "svnames.h"

STATICFNDCL void lvmon_release(void);
STATICFNDCL void view_dbop(unsigned char keycode, viewparm *parmblkptr, mval *thirdarg);

GBLREF	volatile int4 		db_fsync_in_prog;
GBLREF	boolean_t		certify_all_blocks;
GBLREF	bool			undef_inhibit, jobpid;
GBLREF	bool			view_debug1, view_debug2, view_debug3, view_debug4;
GBLREF	bool			zdefactive;
GBLREF	unsigned short		zdefbufsiz;
GBLREF	int4			break_message_mask;
GBLREF	command_qualifier	cmd_qlf, glb_cmd_qlf;
GBLREF	gd_addr			*gd_header;
GBLREF	gd_region		*gv_cur_region;
GBLREF	gv_namehead		*gv_target, *gv_target_list;
GBLREF	gv_namehead		*reset_gv_target;
GBLREF	sgmnt_addrs		*cs_addrs;
GBLREF	sgmnt_data_ptr_t	cs_data;
GBLREF	symval			*curr_symval;
GBLREF	trans_num		local_tn;	/* Transaction number for THIS PROCESS */
GBLREF	int4			zdir_form;
GBLREF	boolean_t		gvdupsetnoop;	/* If TRUE, duplicate SETs update journal but not database (except for curr_tn++) */
GBLREF	boolean_t		badchar_inhibit;
GBLREF	int			gv_fillfactor;
GBLREF	symval			*curr_symval;
GBLREF	uint4			ydbDebugLevel;
GBLREF	boolean_t		lvamon_enabled;
GBLREF	spdesc			stringpool, rts_stringpool;
GBLREF	boolean_t		is_updproc;
GBLREF	uint4			process_id;
GBLREF	uint4			dollar_tlevel;
GBLREF	boolean_t		dmterm_default;
GBLREF	mstr			extnam_str;
GBLREF	jnlpool_addrs_ptr_t	jnlpool;
GBLREF	boolean_t		ydb_ztrigger_output;
OS_PAGE_SIZE_DECLARE
DEBUG_ONLY(GBLREF  tp_region	*tp_reg_list;)	/* Ptr to list of tp_regions for a TP transaction */

error_def(ERR_ACTRANGE);
error_def(ERR_COLLATIONUNDEF);
error_def(ERR_COLLDATAEXISTS);
error_def(ERR_DBFSYNCERR);
error_def(ERR_DBREMOTE);
error_def(ERR_GBLNOMAPTOREG);
error_def(ERR_INVZDIRFORM);
error_def(ERR_ISOLATIONSTSCHN);
error_def(ERR_JNLFLUSH);
error_def(ERR_TPNOSTATSHARE);
error_def(ERR_PATLOAD);
error_def(ERR_PATTABNOTFND);
error_def(ERR_REQDVIEWPARM);
error_def(ERR_SEFCTNEEDSFULLB);
error_def(ERR_TEXT);
error_def(ERR_TRACEON);
error_def(ERR_VIEWCMD);
error_def(ERR_VIEWLVN);
error_def(ERR_YDIRTSZ);
error_def(ERR_ZDEFACTIVE);
error_def(ERR_ACK);

#define MAX_YDIRTSTR 32
#define ZDEFMIN 1024
#define ZDEFDEF 32767
#define ZDEFMAX 65535

#define WRITE_LITERAL(x) (outval.str.len = SIZEOF(x) - 1, outval.str.addr = (x), op_write(&outval))

/* If changing noisolation status within TP and already referenced the global, then error */
#define SET_GVNH_NOISOLATION_STATUS(gvnh, status)								\
{														\
	GBLREF	uint4			dollar_tlevel;								\
														\
	if (!dollar_tlevel || gvnh->read_local_tn != local_tn || status == gvnh->noisolation)			\
		gvnh->noisolation = status;									\
	else													\
		rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_ISOLATIONSTSCHN, 4, gvnh->gvname.var_name.len, 	\
			gvnh->gvname.var_name.addr, gvnh->noisolation, status);					\
}

void	op_view(int numarg, mval *keyword, ...)
{
	boolean_t		dbgdmpenabled, found_reg, old_bool, was_crit, was_skip_gtm_putmsg;
	char			*chptr, label_type[SIZEOF("lower") - 1];
	collseq			*new_lcl_collseq;
	gd_addr			*addr_ptr;
	gd_region		*reg, *r_top, *save_reg;
	gvnh_reg_t		*gvnh_reg;
	gvnh_spanreg_t		*gvspan;
	gv_namehead		*gvnh;
	hash_table_mname	*table;
	ht_ent_mname		*tabent, *table_base_orig, *topent;
	int			acnt, blk_id_sz, clrlen, lcnt, lct, icnt, msk, ncol, nct, size, status, table_size_orig;
	int4			testvalue, tmpzdefbufsiz;
	jnl_buffer_ptr_t	jb;
	lv_blk			*lvbp;
	lv_val			*lv, *lvp, *lvp_top;
	lvmon_var		*lvmon_var_p, *lvmon_vars_base;
	mstr			tmpstr;
	mval			*arg, *nextarg, outval, *arg2;
	noisolation_element	*gvnh_entry;
	sgmnt_addrs		*csa;
	sgmnt_data_ptr_t	csd;
	symval			*cstab, *lvlsymtab;
	uint4			jnl_status, dummy_errno;
	unsigned char		*stp_free_start, *stp_free_end;
	va_list			var;
	viewparm		parmblk, parmblk2;
	viewtab_entry		*vtp;
#	ifdef AUTORELINK_SUPPORTED
	open_relinkctl_sgm	*linkctl;
	relinkrec_t		*linkrec;
#	endif
	int			save_errno;
	static readonly char msg1[] = "Caution: Database Block Certification Has Been ";
	static readonly char lv_msg1[] =
		"Caution: GT.M reserved local variable string pointer duplicate check diagnostic has been";
	static readonly char msg2[] = "Disabled";
	static readonly char msg3[] = "Enabled";
	static readonly char lower[] = "LOWER";
	static readonly char upper[] = "UPPER";
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	VAR_START(var, keyword);
	jnl_status = 0;
	assertpro(1 <= numarg);
	MV_FORCE_STR(keyword);
	numarg--;	/* Remove keyword from count */
	assert(MAX_ARGS >= numarg);
	if (0 < numarg)
	{
		arg = va_arg(var, mval *);
		MV_FORCE_STR(arg);
	} else
		arg = (mval *)NULL;
	vtp = viewkeys(&keyword->str);
	view_arg_convert(vtp, (int)vtp->parm, arg, &parmblk, IS_DOLLAR_VIEW_FALSE);
	switch(vtp->keycode)
	{
#		ifdef UTF8_SUPPORTED
		case VTK_BADCHAR:
			badchar_inhibit = FALSE;
			break;
		case VTK_NOBADCHAR:
			badchar_inhibit = TRUE;
			break;
#		endif
		case VTK_BREAKMSG:
			msk = MV_FORCE_INT(parmblk.value);
			if (!(~(BREAK_MASK_END - 1) & msk))
				break_message_mask = msk;
			else
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_VIEWCMD, 2, RTS_ERROR_MVAL(parmblk.value));
			break;
		case VTK_DEBUG1:
			outval.mvtype = MV_STR;
			view_debug1 = (0 != MV_FORCE_INT(parmblk.value));
			break;
		case VTK_DEBUG2:
			outval.mvtype = MV_STR;
			view_debug2 = (0 != MV_FORCE_INT(parmblk.value));
			break;
		case VTK_DEBUG3:
			outval.mvtype = MV_STR;
			view_debug3 = (0 != MV_FORCE_INT(parmblk.value));
			break;
		case VTK_DEBUG4:
			outval.mvtype = MV_STR;
			view_debug4 = (0 != MV_FORCE_INT(parmblk.value));
			break;
		case VTK_NOSTATSHARE:
		case VTK_STATSHARE:
			TREF(statshare_opted_in) = (NULL != arg)
				? ((VTK_STATSHARE == vtp->keycode) ? SOME_STATS_OPTIN : TREF(statshare_opted_in))
				: ((VTK_STATSHARE == vtp->keycode) ? ALL_STATS_OPTIN : NO_STATS_OPTIN);	/* WARNING fallthough */
		case VTK_DBFLUSH:
		case VTK_DBSYNC:
		case VTK_EPOCH:
		case VTK_FLUSH:
		case VTK_GVSRESET:
		case VTK_JNLFLUSH:
		case VTK_POOLLIMIT:
			view_dbop(vtp->keycode, &parmblk, (numarg > 1) ? va_arg(var, mval *) : (mval *)NULL);
			break;
		case VTK_DMTERM:
			dmterm_default = TRUE;
			break;
		case VTK_NODMTERM:
			dmterm_default = FALSE;
			break;
		case VTK_FULLBOOL:
		case VTK_FULLBOOLWARN:
		case VTK_NOFULLBOOL:

			if ((VTK_NOFULLBOOL == vtp->keycode) && (OLD_SE != TREF(side_effect_handling)))
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_SEFCTNEEDSFULLB);
			old_bool = TREF(ydb_fullbool);
			TREF(ydb_fullbool) = (VTK_FULLBOOL == vtp->keycode) ? FULL_BOOL
				: (VTK_FULLBOOLWARN == vtp->keycode) ? FULL_BOOL_WARN : YDB_BOOL;
			if (old_bool != TREF(ydb_fullbool))
				cache_table_rebuild();
			break;
		case VTK_GDSCERT:
			outval.mvtype = MV_STR;
			op_wteol(1);
			WRITE_LITERAL(msg1);
			certify_all_blocks = (0 != MV_FORCE_INT(parmblk.value));
			if (certify_all_blocks)
				WRITE_LITERAL(msg3);
			else
				WRITE_LITERAL(msg2);
			op_wteol(1);
			break;
		case VTK_GVDUPSETNOOP:
			gvdupsetnoop = (0 != MV_FORCE_INT(parmblk.value));
			break;
		case VTK_LVNULLSUBS:
			TREF(lv_null_subs) = LVNULLSUBS_OK;
			break;
		case VTK_NOLVNULLSUBS:
			TREF(lv_null_subs) = LVNULLSUBS_NO;
			break;
		case VTK_NEVERLVNULLSUBS:
			TREF(lv_null_subs) = LVNULLSUBS_NEVER;
			break;
		case VTK_JNLERROR:
			/* In case of update process, don't let this variable be user-controlled. We always want to error out
			 * if we are about to invoke "jnl_file_lost". This way we will force the operator to fix whatever
			 * caused the jnl_file_lost invocation (e.g. permissions, disk space issues etc.) and restart
			 * the receiver server so replication can resume from wherever we last left. On the other hand,
			 * automatically turning off journaling (and hence replication) (like is a choice for GT.M)
			 * would make resumption of replication much more effort for the user.
			 * This keyword is not documented and appears unused by the test system except to verify that it "works."
			 * The implementation is a hack because it applies a value to all regions, so view_arg_convert supplies
			 * the regions after throwing away the value, which this code picks up straight from arg rather than
			 * from parmblk.value
			 */
			assert(!is_updproc || (JNL_FILE_LOST_ERRORS == TREF(error_on_jnl_file_lost)));
			if (!is_updproc)
			{
				TREF(error_on_jnl_file_lost) = (NULL != arg) ? MV_FORCE_BOOL(arg) : TRUE;
				if (MAX_JNL_FILE_LOST_OPT < TREF(error_on_jnl_file_lost))
					TREF(error_on_jnl_file_lost) = JNL_FILE_LOST_TURN_OFF;
				view_dbop(vtp->keycode, &parmblk, (mval *)NULL);
			}
			break;
		case VTK_JNLWAIT:
			/* Go through all regions that could have possibly been open across all global directories */
			if (!dollar_tlevel)
			{	/* Only if we're not in a TP transaction */
				for (addr_ptr = get_next_gdr(NULL); addr_ptr; addr_ptr = get_next_gdr(addr_ptr))
					for (reg = addr_ptr->regions, r_top = reg + addr_ptr->n_regions; reg < r_top; reg++)
						jnl_wait(reg);
			}
			break;
		case VTK_JOBPID:
			outval.mvtype = MV_STR;
			jobpid = (0 != MV_FORCE_INT(parmblk.value));
			break;
		case VTK_LABELS:
			if ((SIZEOF(upper) > parmblk.value->str.len) && (0 < parmblk.value->str.len))
			{
				for (icnt = parmblk.value->str.len - 1, chptr = parmblk.value->str.addr + icnt; 0 <= icnt ; icnt--)
					label_type[icnt] = TOUPPER(*chptr--);
				if (!memcmp(upper, label_type, parmblk.value->str.len))
					glb_cmd_qlf.qlf &= ~CQ_LOWER_LABELS;
				else  if (!memcmp(lower, label_type, parmblk.value->str.len))
					glb_cmd_qlf.qlf |= CQ_LOWER_LABELS;
				cmd_qlf.qlf = glb_cmd_qlf.qlf;
			}
			break;
		case VTK_NOISOLATION:
			if (NOISOLATION_NULL == parmblk.ni_list.type)
			{
				for (gvnh = gv_target_list; NULL != gvnh; gvnh = gvnh->next_gvnh)
					SET_GVNH_NOISOLATION_STATUS(gvnh, FALSE);
				parmblk.ni_list.type = NOISOLATION_PLUS;
			}
			assert((NOISOLATION_PLUS == parmblk.ni_list.type) || (NOISOLATION_MINUS == parmblk.ni_list.type));
			if (NOISOLATION_PLUS == parmblk.ni_list.type)
			{
				for (gvnh_entry = parmblk.ni_list.gvnh_list; gvnh_entry; gvnh_entry = gvnh_entry->next)
					SET_GVNH_NOISOLATION_STATUS(gvnh_entry->gvnh, TRUE);
			} else
			{
				for (gvnh_entry = parmblk.ni_list.gvnh_list; gvnh_entry; gvnh_entry = gvnh_entry->next)
					SET_GVNH_NOISOLATION_STATUS(gvnh_entry->gvnh, FALSE);
			}
			break;
		case VTK_PATCODE:
			if (arg)
				tmpstr = parmblk.value->str;
			else
				tmpstr.len = 0;
			status = setpattab(&tmpstr);
			if (0 == status)
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_PATTABNOTFND, 2, parmblk.value->str.len,
					parmblk.value->str.addr);
			}
			break;
		case VTK_RESETGVSTATS:
			for (addr_ptr = get_next_gdr(NULL); addr_ptr; addr_ptr = get_next_gdr(addr_ptr))
			{
				for (reg = addr_ptr->regions, r_top = reg + addr_ptr->n_regions; reg < r_top; reg++)
				{
					if (!reg->open)
						continue;
					if (IS_REG_BG_OR_MM(reg))
					{
						csa = &FILE_INFO(reg)->s_addrs;
						memset((char *)csa->gvstats_rec_p, 0, SIZEOF(gvstats_rec_t));
					} else
					{
						assert(REG_ACC_METH(reg) == dba_cm);
					}
				}
			}
			break;
		case VTK_SETENV:
			assert(NULL != arg);	/* arg contains the name of the environment variable */
			if (arg->str.len)
			{
				if (2 > numarg)
				{	/* There should be 2 parameters specified (1 for env var name, 1 for value).
					 * If not error out. In case more than 2 parameters are specified, the rest are ignored.
					 */
					rts_error_csa(CSA_ARG(NULL)
						VARLSTCNT(4) ERR_VIEWARGCNT, 2, STRLEN((const char *)vtp->keyword), vtp->keyword);
				}
				arg2 = va_arg(var, mval *);
				MV_FORCE_STR(arg2);
				ydb_setenv(arg, arg2);
			}
			/* else: Do nothing if an empty (0-length) env var name has been specified */
			break;
		case VTK_UNSETENV:
			assert(NULL != arg);
			if (arg->str.len)
			{
				char	*envvarname;

				/* Set up the env var name first. "unsetenv" needs null-terminated strings whereas the strings
				 * pointed to by the "mval" are not null-terminated. So take a copy in temporarily malloced
				 * memory and free it up before returning.
				 */
				envvarname = malloc(arg->str.len + 1);	/* + 1 for null terminated string, needed by "unsetenv" */
				memcpy(envvarname, arg->str.addr, arg->str.len);
				envvarname[arg->str.len] = '\0';
				status = unsetenv(envvarname);
				if (-1 == status)
				{
					save_errno = errno;
					free(envvarname);
					rts_error_csa(CSA_ARG(NULL) VARLSTCNT(12) ERR_UNSETENVFAIL, 2, arg->str.len, arg->str.addr,
							ERR_SYSCALL, 5, RTS_ERROR_LITERAL("unsetenv()"), CALLFROM, save_errno);
				}
				free(envvarname);
			}
			/* else: Do nothing if an empty (0-length) env var name has been specified */
			break;
		case VTK_YCHKCOLL:
			if (arg)
				lct = MV_FORCE_INT(parmblk.value);
			else
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_REQDVIEWPARM);
			}
			if (0 == lct)
				break;	/* 0 value of collation is always good */
			if ((lct < MIN_COLLTYPE) || (lct > MAX_COLLTYPE))
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_ACTRANGE, 1, lct);
			}
			was_skip_gtm_putmsg = TREF(skip_gtm_putmsg);
			TREF(skip_gtm_putmsg) = TRUE;	/* To avoid ready_collseq from doing gtm_putmsg in case of errors.
							 * not doing so will cause GDECHECK errors in caller (GDE).
							 */
			new_lcl_collseq = ready_collseq(lct);
			TREF(skip_gtm_putmsg) = was_skip_gtm_putmsg;
			if (0 == new_lcl_collseq)
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_COLLATIONUNDEF, 1, lct);
			}
			break;
		case VTK_YDIRTVAL:
			/* This is an internal use only call to VIEW which is used to modify directory
			 * tree entries.  It places a string in in the static array view_ydirt_str.  A subsequent
			 * view to YDIRTREE causes the value to be put in the directory tree.
			 * For example VIEW "YDIRTVAL":$C(55,0,0,0),"YDIRTREE":XYZ would cause global ^XYZ
			 * to have a root block of 0x00000055, on a little-endian computer.
			 * NOTE: it is easy to corrupt a database with these calls.
			 * The use of the "Y" sentinal character indicates that the VIEW keyword is interal
			 * FIS use only, and that FIS will not provide upward compatibility to the user.
			 * These keywords should NOT be used outside of FIS software
			 */
			if (NULL == TREF(view_ydirt_str))
				TREF(view_ydirt_str) = (char *)malloc(MAX_YDIRTSTR + 1);
			TREF(view_ydirt_str_len) = parmblk.value->str.len;
			if ((MAX_YDIRTSTR < TREF(view_ydirt_str_len)) || (0 >=  TREF(view_ydirt_str_len)))
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_YDIRTSZ, 1, TREF(view_ydirt_str_len));
			}
			if (TREF(view_ydirt_str_len) > 0)
				memcpy(TREF(view_ydirt_str), parmblk.value->str.addr, TREF(view_ydirt_str_len));
			break;
		case VTK_YDIRTREE:
			/* See comment under YDIRTVAL above
			 * Restriction: This program will update an existing entry in a directory tree but
			 * will fail if the entry is not present.  So make sure that the global exists before
			 * a YDIRTREE update is performed
			 */
			if ((MAX_YDIRTSTR < TREF(view_ydirt_str_len)) || (0 >=  TREF(view_ydirt_str_len)))
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_YDIRTSZ, 1, TREF(view_ydirt_str_len));
			if (!parmblk.value->str.len)
				RTS_ERROR_CSA_ABT(NULL,
					VARLSTCNT(4) ERR_VIEWCMD, 2, parmblk.value->str.len, parmblk.value->str.addr);
			size = extnam_str.len;		/* internal use of op_gvname should not disturb extended reference */
			op_gvname(VARLSTCNT(1) parmblk.value);
			extnam_str.len = size;
			/* "op_gvname()" changed "gv_currkey" to ^name, which the compiler cannot see, so disable the naked
			 * reference optimization until the next "op_gvname()".
			 */
			SET_GV_NAMENAKED_STATE(NAMENAKED_UNKNOWNREFERENCE);
			gvnh_reg = TREF(gd_targ_gvnh_reg);						/* Set up by op_gvname */
			arg = (numarg > 1) ? va_arg(var, mval *) : NULL;
			if (NULL != arg)
			{
				view_arg_convert(vtp, VTP_DBREGION, arg, &parmblk2, IS_DOLLAR_VIEW_FALSE);
				reg = parmblk2.gv_ptr;
			} else
				reg = (NULL != gvnh_reg) ? gvnh_reg->gd_reg : gv_cur_region;
			if (!(IS_ACC_METH_BG_OR_MM(cs_data->acc_meth)))
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_DBREMOTE, 2, REG_LEN_STR(reg));
			gvspan = (NULL == gvnh_reg) ? NULL : gvnh_reg->gvspan;
			if (NULL != gvspan)
			{
				if ((found_reg = gvnh_spanreg_ismapped(gvnh_reg, gd_header, reg)))	/* WARNING assignment */
				{
					INVOKE_GVCST_SPR_XXX(gvnh_reg, lct = gvcst_spr_data());
				}
			} else
			{
				found_reg = (reg == gv_cur_region);
				if (NULL == gvnh_reg)
					lct = (found_reg && gv_target->root) ? gvcst_data() : 0;
				else
					lct = 0;
			}
			if (!found_reg)
			{
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(6) ERR_GBLNOMAPTOREG, 4,
					parmblk.value->str.len, parmblk.value->str.addr, REG_LEN_STR(reg));
				lct = 0;	/* needed to silence [-Wsometimes-uninitialized] warning from CLang/LLVM */
			}
			if (lct)
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERR_COLLDATAEXISTS, 4, LEN_AND_LIT("^"),
					RTS_ERROR_MVAL(parmblk.value));
			assert(INVALID_GV_TARGET == reset_gv_target);
			reset_gv_target = gv_target;
			gv_target = cs_addrs->dir_tree;		/* Trick the put program into using the directory tree */
			/* The value becomes the whole directory tree record of the global, which is a root block number,
			 * optionally followed by a collation record. A value of any other length would make later accesses
			 * read the root block number from the wrong bytes, i.e. damage the database. So reject it. The size
			 * of a root block number is that of the directory tree leaf block that has (or would have) the record
			 * of the global, which the get below finds.
			 */
			op_fngvget(&outval);
			blk_id_sz = SIZEOF_BLK_ID(IS_64_BLK_ID(gv_target->hist.h[0].buffaddr));
			if ((blk_id_sz != TREF(view_ydirt_str_len)) && ((blk_id_sz + COLL_SPEC_LEN) != TREF(view_ydirt_str_len)))
			{
				RESET_GV_TARGET(DO_GVT_GVKEY_CHECK);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_YDIRTSZ, 1, TREF(view_ydirt_str_len));
			}
			outval.mvtype = MV_STR;
			outval.str.len = TREF(view_ydirt_str_len);
			outval.str.addr = (char *)TREF(view_ydirt_str);
			op_gvput(&outval);
			RESET_GV_TARGET(DO_GVT_GVKEY_CHECK);
			gv_target->root = 0;
			/* Now that root is set to 0, the next access to this global will go through gvcst_root_search which will
			 * re-initialize "nct", "act" and "ver" accordingly and also initialize "collseq" ONLY IF "act" is non-zero.
			 * Since we do not know if "act" will be 0 or not in gvcst_root_search, let us reset "collseq" to NULL here.
			 */
			gv_target->collseq = NULL;
			/* Another process that accessed this global before the update has the collation of the old record,
			 * and goes on building keys with that collation, which can store a key with a numeric subscript in a
			 * global whose numeric subscripts now collate as strings (DBNONUMSUBS). So make every other process
			 * redo its root searches, which read the collation from the directory tree, before its next commit
			 * (see the MISMATCH_ROOT_CYCLES checks in "t_end" and "tp_tend"). A VIEW "YDIRTREE" in a TP transaction
			 * (which %GBLDEF does not allow) takes effect only at TCOMMIT, so this is done only outside TP.
			 */
			if (!dollar_tlevel)
			{	/* The update above was to the directory tree of cs_addrs (gv_target was cs_addrs->dir_tree), so that
				 * is the region whose cycle to change. "reg" can be another region of a spanned global.
				 */
				csa = cs_addrs;
				was_crit = csa->now_crit;
				if (!was_crit)
					grab_crit(gv_cur_region, NOT_APPLICABLE);
				/* This process has nothing to redo for this update (its own root of the global was reset above).
				 * So keep its cycle in step, unless something else had already changed the shared cycle.
				 */
				if (csa->root_search_cycle == csa->nl->root_search_cycle)
					csa->root_search_cycle++;
				csa->nl->root_search_cycle++;
				if (!was_crit)
					rel_crit(gv_cur_region);
			}
			break;
		case VTK_YLCT:
			if (arg)
				lct = MV_FORCE_INT(parmblk.value);
			else
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_REQDVIEWPARM);
			}
			nextarg = NULL;
			ncol = -1;
			if (numarg > 1)
			{
				nextarg = va_arg(var, mval *);
				ncol = MV_FORCE_INT(nextarg);
			}
			nextarg = NULL;
			nct = -1;
			if (numarg > 2)
			{
				nextarg = va_arg(var, mval *);
				nct = MV_FORCE_INT(nextarg);
			}
			if ((-1 == lct) && (-1 == ncol) && (-1 == nct))
				break;
			/* lct = -1 indicates user wants to change only ncol, not lct */
			if (-1 != lct)
			{
				if ((lct < MIN_COLLTYPE) || (lct > MAX_COLLTYPE))
				{
					va_end(var);
					RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_ACTRANGE, 1, lct);
				}
			}
			/* At this point, verify that there is no local data with subscripts */
			for (cstab = curr_symval; cstab; cstab = cstab->last_tab)
			{
				assert(cstab->h_symtab.top == cstab->h_symtab.base + cstab->h_symtab.size);
				for (tabent = cstab->h_symtab.base, topent = cstab->h_symtab.top; tabent < topent; tabent++)
				{
					if (HTENT_VALID_MNAME(tabent, lv_val, lv))
					{
						assert(LV_IS_BASE_VAR(lv));
						if (lv && LV_HAS_CHILD(lv))
						{
							va_end(var);
							RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(6) ERR_COLLDATAEXISTS, 4,
								LEN_AND_LIT("subscripted "), LEN_AND_LIT("local"));
						}
					}
				}
			}
			if (-1 != lct)
			{
				if (0 != lct)
				{
					new_lcl_collseq = ready_collseq(lct);
					if (0 == new_lcl_collseq)
					{
						va_end(var);
						RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(3) ERR_COLLATIONUNDEF, 1, lct);
					}
					TREF(local_collseq) = new_lcl_collseq;
				} else
				{
					TREF(local_collseq) = 0;
					if (NULL != TREF(lcl_coll_xform_buff))
					{
						assert(0 < TREF(max_lcl_coll_xform_bufsiz));
						free(TREF(lcl_coll_xform_buff));
						TREF(lcl_coll_xform_buff) = NULL;
						TREF(max_lcl_coll_xform_bufsiz) = 0;
					}
				}
			}
			if (0 <= ncol)
				TREF(local_collseq_stdnull) = (ncol ? TRUE: FALSE);
			if (0 <= nct)
				TREF(local_coll_nums_as_strings) = (nct ? TRUE: FALSE);
			break;
		case VTK_PATLOAD:
			if (!load_pattern_table(parmblk.value->str.len, parmblk.value->str.addr))
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_PATLOAD, 2, parmblk.value->str.len,
					parmblk.value->str.addr);
			}
			break;
		case VTK_NOUNDEF:
			undef_inhibit = TRUE;
			break;
		case VTK_UNDEF:
			undef_inhibit = FALSE;
			break;
		case VTK_TESTPOINT:
			testvalue = MV_FORCE_INT(parmblk.value);
			set_testpoint(testvalue);
			break;
		case VTK_ZDEFER:
			if (zdefactive)
			{
				va_end(var);
				RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_ZDEFACTIVE);
			}
			zdefactive = TRUE;
			tmpzdefbufsiz = MV_FORCE_INT(parmblk.value);
			if (1 == tmpzdefbufsiz)
				tmpzdefbufsiz = ZDEFDEF;
			else if (tmpzdefbufsiz < ZDEFMIN)
				tmpzdefbufsiz = ZDEFMIN;
			else if (tmpzdefbufsiz > ZDEFMAX)
				tmpzdefbufsiz = ZDEFMAX;
			zdefbufsiz = (unsigned short)tmpzdefbufsiz;
			break;
		case VTK_ZFLUSH:
			/* Only MUMPS and LKE are valid gnp clients. Do the ZFLUSH only in that case.
			 * In other cases e.g. MUPIP (update process) running a trigger that does a VIEW "ZFLUSH"
			 * skip it without issuing an error (more user-friendly behavior).
			 */
			if (IS_LIBGNPCLIENT)
				gvcmz_zflush();
			break;
		case VTK_TRACE :
			testvalue = MV_FORCE_INT(parmblk.value);
			if (testvalue)
			{
				if (2 > numarg)
				{
					va_end(var);
					RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_TRACEON);
				}
				arg = va_arg(var, mval *);
				MV_FORCE_STR(arg);
				turn_tracing_on(arg, FALSE, TRUE);
			} else
			{
				if (2 == numarg)
				{
					arg = va_arg(var, mval *);
					MV_FORCE_STR(arg);
					turn_tracing_off(arg);
				} else
					turn_tracing_off(NULL);
			}
			break;
		case VTK_ZDIR_FORM:			/* Vestigial remnant from VMS - to be removed in the future */
			break;
		case VTK_FILLFACTOR:
			testvalue = MV_FORCE_INT(parmblk.value);
			if (MAX_FILLFACTOR < testvalue)
				testvalue = MAX_FILLFACTOR;
			else if (MIN_FILLFACTOR > testvalue)
				testvalue = MIN_FILLFACTOR;
			gv_fillfactor = testvalue;
			break;
		case VTK_STPGCOL:
			INVOKE_STP_GCOL(0);
			break;
		case VTK_STPGCOLFREE:
			/* Garbage collect the runtime stringpool, then return to the operating system the physical memory of
			 * the whole pages in its unused part, and of the free pages in the C library heap. A garbage collection
			 * that leaves enough of the stringpool unused shrinks it, which leaves less for the madvise() below.
			 */
			assert(stringpool.base == rts_stringpool.base);
			INVOKE_STP_GCOL(0);
			stp_free_start = (unsigned char *)ROUND_UP2((UINTPTR_T)stringpool.free, OS_PAGE_SIZE);
			stp_free_end = (unsigned char *)ROUND_DOWN2((UINTPTR_T)stringpool.top, OS_PAGE_SIZE);
			if (stp_free_start < stp_free_end)
			{	/* MADV_DONTNEED frees the physical memory of these pages but keeps them mapped, so the stringpool
				 * keeps its size, and a page reads back as zeros the next time it is used. No code relies on the
				 * contents of the unused part of the stringpool. The range ends at or below "stringpool.top", short
				 * of the spare space that "stp_init" maps past it. The stringpool is an anonymous mapping from
				 * "stp_mmap" that malloc() does not manage, so malloc_trim() below does not release these pages.
				 */
				status = madvise(stp_free_start, stp_free_end - stp_free_start, MADV_DONTNEED);
				assert(0 == status);
			}
			/* As gtm_malloc turns off mmap() allocations with mallopt(M_MMAP_MAX, 0), free() returns memory to the
			 * operating system only from the top of the heap; freed blocks below a block in use, for example the
			 * memory of local variables freed by a KILL, stay resident. Since glibc 2.8, malloc_trim(0) applies
			 * MADV_DONTNEED to the whole pages of every free block in the heap, not just to the free memory at its
			 * top. musl has no malloc_trim().
			 */
#			ifndef __MUSL
			malloc_trim(0);
#			endif
			break;
		case VTK_STPGCOLNOSORT:
			/* The below usages of "stringpool.stp_gcol_nosort" assume that the current stringpool is the runtime
			 * stringpool (as "stp_gcol_nosort" is maintained only for that stringpool and not for the indirection
			 * stringpool). This is asserted below.
			 */
			assert(stringpool.base == rts_stringpool.base);
			if (1 == numarg)
			{
				testvalue = MV_FORCE_INT(parmblk.value);
				if (0 < testvalue)
					stringpool.stp_gcol_nosort = TRUE;
				else if (FALSE == testvalue)
					stringpool.stp_gcol_nosort = FALSE;
			} else
				rts_error_csa(CSA_ARG(NULL)
					VARLSTCNT(4) ERR_VIEWARGCNT, 2, STRLEN((const char *)vtp->keyword), vtp->keyword);
			break;
		case VTK_LVGCOL:
			als_lvval_gc();
			break;
		case VTK_LVREHASH:
			/* This doesn't actually expand or contract the local variable hash table but does cause it to be
			 * rebuilt. Then we need to do the same sort of cleanup that add_hashtab_mname_symval does.
			 */
			/* Step 1: remember table we started with */
			table = &curr_symval->h_symtab;
			table_base_orig = table->base;
			table_size_orig = table->size;
			/* Step 2 - rebuild the local variable hash table */
			/* We'll do the base release once we do the reparations */
			DEFER_BASE_REL_HASHTAB(table, TRUE);
			expand_hashtab_mname(&curr_symval->h_symtab, curr_symval->h_symtab.size);
			/* Step 3 - repair the l_symtab entries on the stack from the rebuilt hash table */
			if (table_base_orig != curr_symval->h_symtab.base)
			{	/* Only needed if expansion was successful */
				als_lsymtab_repair(table, table_base_orig, table_size_orig);
				FREE_BASE_HASHTAB(table, table_base_orig);
			}
			DEFER_BASE_REL_HASHTAB(table, FALSE);
			break;
		case VTK_STORDUMP:
#			ifdef DEBUG
			if (ydb_white_box_test_case_enabled
				&& (WBTEST_HOLD_CRIT_TILL_LCKALERT == ydb_white_box_test_case_number))
			{	/* Hold crit for a long enough interval to generate lock alert which then does a continue_proc */
				grab_crit(gv_cur_region, WS_78);
				icnt = TREF(continue_proc_cnt);
				DBGGSSHR((LOGFLAGS, "op_view: Pid %d, initial icnt: %d\n", process_id, icnt));
				for (lcnt = 0; (MUTEXLCKALERT_INTERVAL * 12) > lcnt; lcnt++)
				{	/* Poll for icnt to be increased - check every quarter second */
					SHORT_SLEEP(250);	/* Quarter second nap */
					if (TREF(continue_proc_cnt) > icnt)
						break;
					DBGGSSHR((LOGFLAGS, "op_view: loop: %d - continue_proc_cnt: %d\n", lcnt,
						  TREF(continue_proc_cnt)));
				}
				DBGGSSHR((LOGFLAGS, "op_view: pid %d, lcnt: %d, icnt: %d, continue_proc_cnt: %d\n",
					  process_id, lcnt, icnt, TREF(continue_proc_cnt)));
				rel_crit(gv_cur_region);
			} else		/* If we do the white box test, avoid the rest */
#			endif
			if (ydbDebugLevel)
			{	/* ydb_dbglvl must be non-zero to have hope of printing a storage dump */
				dbgdmpenabled = (GDL_SmDump & ydbDebugLevel);
				ydbDebugLevel |= GDL_SmDump;		/* Turn on indicator to force print */
				printMallocDump();
				if (!dbgdmpenabled)
					ydbDebugLevel &= (~GDL_SmDump);	/* Shut indicator back off */
			}
			break;
		case VTK_LOGTPRESTART:
			/* The TPRESTART logging frequency can be specified through environment variable or
			 * through VIEW command. The default value for logging frequency is 1 if value is
			 * not specified in the view command and env variable is not defined. There are 4
			 * possible combinations which will determine the final value of logging frequency
			 * depending upon whether value is specified in the VIEW command or env variables
			 * is defined. These combinations are summarized in the following table.
			 *
			 *	value in	environment	Final
			 *	VIEW command 	variable	value
			 *	X		X		1
			 *	X		A		A
			 *	B		X		B
			 *	B		C		B
			 */
			if (!numarg)
			{
				if (!TREF(tprestart_syslog_delta))
					TREF(tprestart_syslog_delta) = 1;
			} else
			{
				TREF(tprestart_syslog_delta) = MV_FORCE_INT(parmblk.value);
				if (0 > TREF(tprestart_syslog_delta))
					TREF(tprestart_syslog_delta) = 0;
			}
			TREF(tp_restart_count) = 0;
			break;
		case VTK_NOLOGTPRESTART:
			TREF(tprestart_syslog_delta) = 0;
			break;
		case VTK_LOGNONTP:
			if (!numarg)
			{
				if (!TREF(nontprestart_log_delta))
					TREF(nontprestart_log_delta) = 1;
			} else
			{
				TREF(nontprestart_log_delta) = MV_FORCE_INT(parmblk.value);
				if (0 > TREF(nontprestart_log_delta))
					TREF(nontprestart_log_delta) = 0;
			}
			TREF(nontprestart_count) = 0;
			break;
		case VTK_NOLOGNONTP:
			TREF(nontprestart_log_delta) = 0;
			break;
		case VTK_LINK:
			init_relink_allowed(&parmblk.value->str);
			break;
#		ifdef DEBUG_ALIAS
		case VTK_LVAMONOUT:
			als_lvamon_output();
			break;
		case VTK_LVAMONSTART:
			lvamon_enabled = TRUE;	/* Enable lv_val monitoring */
			/* Clear any existing marks on all lv_vals */
			for (lvlsymtab = curr_symval; lvlsymtab; lvlsymtab = lvlsymtab->last_tab)
			{
				for (lvbp = curr_symval->lv_first_block; lvbp; lvbp = lvbp->next)
				{
					for (lvp = (lv_val *)LV_BLK_GET_BASE(lvbp), lvp_top = LV_BLK_GET_FREE(lvbp, lvp);
							lvp < lvp_top; lvp++)
					{
						assert(LV_IS_BASE_VAR(lv));
						lvp->lvamon_mark = FALSE;
					}
				}
			}
			break;
		case VTK_LVAMONSTOP:
			als_lvamon_output();
			lvamon_enabled = FALSE;
			break;
#		endif
#		ifdef DEBUG
		case VTK_LVDMP:		/* Write partial lv_val into to output device */
			outval.mvtype = MV_STR;
			lv = (lv_val *)parmblk.value;
			util_out_print("", RESET);	/* Reset the buffer */
			util_out_print("LV: !AD  addr: 0x!XJ  mvtype: 0x!4XW  sign: !UB  exp: !UL  m[0]: !UL [0x!XL]  "
					"m[1]: !UL [0x!XL]  str.len: !UL  str.addr: 0x!XJ", SPRINT, arg->str.len, arg->str.addr,
					lv, lv->v.mvtype, lv->v.sgn, lv->v.e, lv->v.m[0], lv->v.m[0], lv->v.m[1], lv->v.m[1],
					lv->v.str.len, lv->v.str.addr);
			outval.str.addr = TREF(util_outptr);
			outval.str.len = STRLEN(TREF(util_outptr));
			op_write(&outval);
			op_wteol(1);
			break;
#		endif
		case VTK_LVMON:
			if (0 < numarg)
			{	/* A variable list was supplied - Need a new table but first free any existing old table first */
				if (NULL != TREF(lvmon_vars_anchor))
					lvmon_release();			/* Table exists. Free allocated var names/values */
				numarg = MIN(numarg, MAX_ARGS);			/* 4SCA: Apply MIN for supposed integer overflow */
				TREF(lvmon_vars_count) = numarg;		/* Elements in this table */
				size = numarg * SIZEOF(lvmon_var);		/* Byte size of new table */
				lvmon_vars_base = TREF(lvmon_vars_anchor) = malloc(size);	/* Allocate new table */
				memset(lvmon_vars_base, 0, size);		/* Clear new table */
				for (acnt = numarg, lvmon_var_p = lvmon_vars_base;  0 < acnt; acnt--, lvmon_var_p++)
				{	/* Load up new table from args given */
					MV_FORCE_STR(arg);
					if (0 == arg->str.len)
					{	/* bad argument */
						free(TREF(lvmon_vars_anchor));			/* Release the table */
						TREF(lvmon_vars_anchor) = NULL;
						TREF(lvmon_vars_count) = 0;
						TREF(lvmon_active) = FALSE;			/* No monitoring active now */
						RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_VIEWLVN, 2, arg->str.len,
							arg->str.addr);
					}
					lvmon_var_p->lvmv.var_name.len = arg->str.len;
					lvmon_var_p->lvmv.var_name.addr = malloc(arg->str.len);
					memcpy(lvmon_var_p->lvmv.var_name.addr, arg->str.addr, arg->str.len);
					COMPUTE_HASH_MNAME(&lvmon_var_p->lvmv);	/* Set hash value for var name */
					if (1 < acnt)				/* If another var to fetch, do so */
						arg = va_arg(var, mval *);
				}
				TREF(lvmon_active) = TRUE;			/* We are active now */
			} else
			{
				if (NULL != TREF(lvmon_vars_anchor))
					lvmon_release();			/* No vars specified - free what have if any */
				TREF(lvmon_active) = FALSE;			/* No monitoring active now */
			}
			break;
		case VTK_ZTRIGGER_OUTPUT:
			ydb_ztrigger_output = (0 != MV_FORCE_INT(parmblk.value));
			break;
#		ifdef DEBUG
		case VTK_DWB:		/* Drive white box test - cases can be stacked in here */
			if (WBTEST_ENABLED(WBTEST_YDB_SETSTATSOFF))
			{
				view_dbop(vtp->keycode, &parmblk, (numarg > 1) ? va_arg(var, mval *) : (mval *)NULL);
			}
			break;
#		endif	/* DEBUG */
		case VTK_GBLDIRLOAD:;
			gd_addr		*reloaded_gd;
			mval		tmp_mv, *new_zgbldir;

			/* Load a gld file. Force reload it even if it has already been loaded.
			 * Hence "TRUE" as the last parameter below.
			 */
			reloaded_gd = zgbldir_opt(parmblk.value, FALSE, TRUE);
			assert(NULL != reloaded_gd);
			UNUSED(reloaded_gd);
			if (0 != parmblk.value->str.len)
				new_zgbldir = parmblk.value;
			else
			{	/* Use the default gld name if the empty string has been specified.
				 * The same name that $ZGBLDIR would get assigned to in a SET $ZGBLDIR="".
				 */
				gdr_name	*name;

				name = zgbldir_name_lookup_only(parmblk.value);
				assert(NULL != name);
				tmp_mv.mvtype = MV_STR;
				assert(0 != name->exp_name.len);
				tmp_mv.str = name->exp_name;
				new_zgbldir = &tmp_mv;
			}
			/* Switch to the new gld and make it the current/active one */
			assert(0 != new_zgbldir->str.len);
			dollar_zgbldir.str.len = 0;	/* This forces the "op_svput" call below to do a "zgbldir()"
							 * and switch "gd_header" to the reloaded gld structure because
							 * "new_zgbldir->str.len" (asserted as non-zero above) is different
							 * from "dollar_zgbldir.str.len" (which is set to 0 here).
							 */
			op_svput(SV_ZGBLDIR, new_zgbldir);
			break;
		default:
			va_end(var);
			RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_VIEWCMD, 2, STRLEN((const char *)vtp->keyword), vtp->keyword);
	}
	va_end(var);
	return;
}

/* Routine to locate the structure associated with local variable monitoring across given points in GTM code
 * and release all of:
 *   1. The malloc'd variable names.
 *   2. The malloc'd variable values.
 *   3. The array of lvmon_vars structures anchored at TREF(lvmon_var_anchor).
 */
STATICFNDEF void lvmon_release(void)
{
	int		acnt;
	lvmon_var	*lvmon_var_p, *lvmon_vars_base;
	lvmon_value_ent	*lvmon_val_ent_p;
	int		ecnt;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	for (acnt = TREF(lvmon_vars_count), lvmon_var_p = TREF(lvmon_vars_anchor); 0 < acnt; acnt--, lvmon_var_p++)
	{
		assert(NULL != lvmon_var_p->lvmv.var_name.addr);
		if (NULL != lvmon_var_p->lvmv.var_name.addr)
		{
			free(lvmon_var_p->lvmv.var_name.addr);	/* Free var name */
			lvmon_var_p->lvmv.var_name.addr = NULL;
		}
		for (ecnt = MAX_LVMON_VALUES, lvmon_val_ent_p = &lvmon_var_p->values[0]; 0 < ecnt; ecnt--, lvmon_val_ent_p++)
		{
			if (NULL != lvmon_val_ent_p->varvalue.addr)
			{
				free(lvmon_val_ent_p->varvalue.addr);
				lvmon_val_ent_p->varvalue.addr = NULL;
			}
		}
	}
	free(TREF(lvmon_vars_anchor));		/* Release the old table */
	TREF(lvmon_vars_anchor) = NULL;
}

STATICFNDEF void view_dbop(unsigned char keycode, viewparm *parmblkptr, mval *thirdarg)
{
	boolean_t		was_crit;
	gd_region		*reg, *r_top, *save_reg, *statsDBreg;
	jnlpool_addrs_ptr_t	save_jnlpool;
	int			icnt, lcnt, save_errno, status;
	int4			nbuffs;
	jnl_buffer_ptr_t	jb;
	tp_region		*region_list, *rg;
	sgmnt_addrs		*csa;
	sgmnt_data_ptr_t	csd;
	uint4			jnl_status, dummy_errno, wcsflu_parms;
	unix_db_info		*udi;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	if (NULL == gd_header)		/* Open gbldir */
		gvinit();
	save_reg = gv_cur_region;
	save_jnlpool = jnlpool;
	region_list = (tp_region *)parmblkptr->gv_ptr;
	assert((NULL != region_list) && (region_list != tp_reg_list));
	for (rg = region_list; NULL != rg; rg = rg->fPtr)
	{
		reg = rg->reg;
		assert(!(IS_STATSDB_REG(reg)));		/* taken care of by view_arg_convert */
		assert(reg->open);			/* taken care of by view_arg_convert */
		TP_CHANGE_REG(reg);
		/* note that the jnlpool needs to be initialized and validated for options which could write to the database
		 * so instance freeze can be honored.  No data is writtern just file header, etc. so OK on secondary
		 */
		switch(keycode)
		{
			case VTK_DBFLUSH:
				if (!reg->read_only)
				{
					JNLPOOL_INIT_IF_NEEDED(cs_addrs, cs_data, cs_addrs->nl, SCNDDBNOUPD_CHECK_FALSE);
					/* Negatives treated as zero */
					nbuffs = (NULL != thirdarg) ? MV_FORCE_INT(thirdarg) : cs_addrs->nl->wcs_active_lvl;
					JNL_ENSURE_OPEN_WCS_WTSTART(cs_addrs, reg, nbuffs, NULL, FALSE, dummy_errno);
				}
				break;
			case VTK_DBSYNC:
				if (!reg->read_only)
				{
					csa = cs_addrs;
					udi = FILE_INFO(reg);
					JNLPOOL_INIT_IF_NEEDED(cs_addrs, cs_data, cs_addrs->nl, SCNDDBNOUPD_CHECK_FALSE);
					DB_FSYNC(reg, udi, csa, db_fsync_in_prog, save_errno);
					if (0 != save_errno)
					{
						send_msg_csa(CSA_ARG(csa) VARLSTCNT(5) ERR_DBFSYNCERR, 2, DB_LEN_STR(reg),
								save_errno);
						save_errno = 0;
					}
				}
				break;
			case VTK_EPOCH:
			case VTK_FLUSH:
				if (!reg->read_only  && !FROZEN_CHILLED(cs_addrs))
				{
					JNLPOOL_INIT_IF_NEEDED(cs_addrs, cs_data, cs_addrs->nl, SCNDDBNOUPD_CHECK_FALSE);
					ENSURE_JNL_OPEN(cs_addrs, gv_cur_region);
					/* We should NOT invoke wcs_recover here because it's possible we are in the final retry
					 * of a TP transaction. In this case, we likely have pointers to non-dirty global buffers
					 * in our transaction histories. Doing cache recovery could dry clean most of these buffers.
					 * And that might cause us to get confused, attempt to restart, and incorrectly issue a
					 * TPFAIL error because we are already in the final retry. By passing the WCSFLU_IN_COMMIT
					 * bit, we instruct wcs_flu to avoid wcs_recover.
					 */
					wcsflu_parms = WCSFLU_FLUSH_HDR | WCSFLU_WRITE_EPOCH | WCSFLU_SPEEDUP_NOBEFORE;
					if (dollar_tlevel)
						wcsflu_parms |= WCSFLU_IN_COMMIT;
					wcs_flu(wcsflu_parms);
				}
				break;
			case VTK_GVSRESET:
				change_reg();
				if (!reg->read_only)
					CLRGVSTATS(cs_addrs);
				/* Reset process stats in either process-private storage or a shared statsDB record */
				memset((char *)cs_addrs->gvstats_rec_p, 0, SIZEOF(gvstats_rec_t));
				break;
			case VTK_JNLERROR:
				if (!reg->read_only)
				{
					csa = cs_addrs;
					csd = csa->hdr;
					if (JNL_ENABLED(csd))
					{
						was_crit = csa->now_crit;
						if (!was_crit)
							grab_crit(reg, NOT_APPLICABLE);
						if (JNL_ENABLED(csd))
							csa->jnl->error_reported = FALSE;
						if (!was_crit)
							rel_crit(reg);
					}
				}
				break;
			case VTK_JNLFLUSH:
				csa = cs_addrs;
				csd = csa->hdr;
				if (JNL_ENABLED(csd))
				{
					JNLPOOL_INIT_IF_NEEDED(cs_addrs, cs_data, cs_addrs->nl, SCNDDBNOUPD_CHECK_FALSE);
					was_crit = csa->now_crit;
					if (!was_crit)
						grab_crit(reg, WS_32);
					if (JNL_ENABLED(csd))
					{
						jnl_status = jnl_ensure_open(reg, csa);
						if (0 == jnl_status)
						{
							jb = csa->jnl->jnl_buff;
							if (SS_NORMAL == (jnl_status = jnl_flush(reg)))
							{
								assert(jb->dskaddr == jb->freeaddr);
								assert(jb->freeaddr == jb->rsrv_freeaddr);
								jnl_fsync(reg, jb->dskaddr);
								assert(jb->freeaddr == jb->fsync_dskaddr);
							} else
							{
								send_msg_csa(CSA_ARG(csa) VARLSTCNT(9) ERR_JNLFLUSH, 2,
									JNL_LEN_STR(csd), ERR_TEXT, 2,
									RTS_ERROR_TEXT("Error with journal flush during op_view"),
									jnl_status);
								assert(FALSE);
							}
						} else
							send_msg_csa(CSA_ARG(csa) VARLSTCNT(6) jnl_status, 4, JNL_LEN_STR(csd),
									DB_LEN_STR(reg));
					}
					if (!was_crit)
						rel_crit(reg);
				}
				break;
			case VTK_POOLLIMIT:
				csa = cs_addrs;
				csd = csa->hdr;
				set_gbuff_limit(&csa, &csd, thirdarg);
#				ifdef DEBUG
				if (WBTEST_ENABLED(WBTEST_CUSTERR_FREEZE))
				{	/* Force an undocumented error and see if it freezes an instance */
					util_out_print("In Whitebox Test : WBTEST_CUSTERR_FREEZE", TRUE);
					send_msg_csa(CSA_ARG(csa) VARLSTCNT(1) ERR_ACK);
				}
#				endif	/* DEBUG */
				break;
			case VTK_STATSHARE:
				assert(!IS_STATSDB_REG(reg));
				BASEDBREG_TO_STATSDBREG(reg, statsDBreg);
				if (!(RDBF_NOSTATS & cs_addrs->hdr->reservedDBFlags))
				{
					cs_addrs->reservedDBFlags &= ~RDBF_NOSTATS;
					if (0 < dollar_tlevel)		/* Can't do this in TP */
						RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_TPNOSTATSHARE);
					gvcst_init_statsDB(reg, DO_STATSDB_INIT_TRUE);
				}
				break;
			case VTK_NOSTATSHARE:
				assert(!IS_STATSDB_REG(reg));
				cs_addrs->reservedDBFlags |= RDBF_NOSTATS;
				BASEDBREG_TO_STATSDBREG(reg, statsDBreg);
				if (statsDBreg->statsDB_setup_completed)
				{	/* Don't bother to opt-out if not set up - it just confuses things */
					if (0 < dollar_tlevel)		/* Can't do this in TP */
						RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_TPNOSTATSHARE);
					gvcst_remove_statsDB_linkage(reg);
				}
				break;
#			ifdef DEBUG
			case VTK_DWB:		/* Additional wbox cases can be added here and triggered when enabled */
				if (WBTEST_ENABLED(WBTEST_YDB_SETSTATSOFF))
				{
					gtm_uint64_t		*cntr_p, offset;
					int			i;
					node_local_ptr_t	cnl;

					csa = cs_addrs;
					cnl = csa->nl;
					for (offset = 0, cntr_p = (gtm_uint64_t *)&cnl->gvstats_rec;
					     offset < sizeof(gvstats_rec_t);
					     offset += sizeof(gtm_uint64_t), cntr_p++)
					{
						*cntr_p = offset;
					}
				}
#			endif /* DEBUG */
		}
	}
	gv_cur_region = save_reg;
	change_reg();
	if (save_jnlpool && (save_jnlpool != jnlpool))
		jnlpool = save_jnlpool;
	return;
}
