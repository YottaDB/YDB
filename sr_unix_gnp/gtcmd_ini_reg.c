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

#include <sys/types.h>
#include <errno.h>

#include "gtm_unistd.h"
#include "gtm_limits.h"
#include "gtm_stdlib.h"
#include "gtm_stat.h"
#include "gtm_stdio.h"
#include "gtm_string.h"
#include "gdsroot.h"
#include "gdsbt.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsblk.h"
#include "gdsfhead.h"
#include "filestruct.h"
#include "lockconst.h"
#include "hashtab_mname.h"
#include "cmidef.h"
#include "cmmdef.h"
#include "eintr_wrappers.h"
#include "copy.h"
#include "is_gdid.h"
#include "gtcmd.h"
#include "min_max.h"
#include "mu_gv_cur_reg_init.h"

GBLREF cm_region_head	*reglist;
GBLREF gd_region	*gv_cur_region;
GBLREF sgmnt_addrs	*cs_addrs;
GBLREF sgmnt_data_ptr_t	cs_data;

error_def (ERR_DBOPNERR);
error_def (ERR_DBPRIVERR);
error_def (ERR_FILEPATHTOOLONG);

/* The server must restrict which database files it is willing to open on a remote peer's behalf.
 * The operator names a directory via $gtcm_gnp_allowed_dbdir.
 * Only files whose canonical (realpath) location lies under that directory are accepted.
 * If the variable is unset, empty, or has a directory that does not resolve, rejects all database open requests.
 * When deliberately set to "/", it restores the historical allow-any-path behavior.
 */
STATICFNDEF boolean_t gtcmd_db_path_authorized(char *req_path, char *real_fn, uint4 *real_len)
{
	static boolean_t	initialized = FALSE;
	static char			allow_dir[GTM_PATH_MAX];
	static uint4		allow_len = 0;
	char				*envval;
	uint4				rlen;

	if (!initialized)
	{
		initialized = TRUE;
		envval = GETENV("gtcm_gnp_allowed_dbdir");
		if ((NULL != envval) && ('\0' != envval[0]) && (NULL != realpath(envval, allow_dir)))
			allow_len = STRLEN(allow_dir);
	}
	if (0 == allow_len)
		return FALSE;
	if (NULL == realpath(req_path, real_fn))
	{	/* In allow-all mode a path that does not resolve is an open error, preserving the DBOPNERR behavior.
		 * In restricted mode stay fail-closed (DBPRIVERR) so we do not leak existence of paths outside the allowlist.
		 */
		if ((1 == allow_len) && ('/' == allow_dir[0]))
			RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(5) ERR_DBOPNERR, 2, (int4)STRLEN(req_path), req_path, errno);
		return FALSE;
	}
	rlen = STRLEN(real_fn);
	if (MAX_FN_LEN < rlen)
	{	/* In allow-all mode, this is a filename-length problem, preserving the FILEPATHTOOLONG behavior.
		 * In restricted mode stay fail-closed (DBPRIVERR) so we do not leak existence of paths outside the allowlist.
		 */
		if ((1 == allow_len) && ('/' == allow_dir[0]))
			RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(1) ERR_FILEPATHTOOLONG);
		return FALSE;
	}
	*real_len = rlen;
	/* allow_dir of "/" admits everything; otherwise require canonical path to be strictly inside allow_dir */
	if ((1 == allow_len) && ('/' == allow_dir[0]))
		return TRUE;
	if ((rlen <= allow_len) || (0 != memcmp(real_fn, allow_dir, allow_len)) || ('/' != real_fn[allow_len]))
		return FALSE;
	return TRUE;
}


cm_region_head *gtcmd_ini_reg(connection_struct *cnx)
{
	cm_region_head  *last, *ptr;
	struct stat		stat_buf;
	unsigned char	*fname, buff[MAX_FN_LEN + 1];
	char			real_fn[GTM_PATH_MAX];
	unsigned short	len;
	uint4			status, retlen;
	unsigned char	ch, node[MAX_HOST_NAME_LEN], *tmp_ptr;
	sgmnt_addrs		*csa;

	ptr = 0;
	fname = cnx->clb_ptr->mbf;
	fname++;
	GET_USHORT(len, fname); 	/* len = *((unsigned short *)fname); */
	fname += SIZEOF(unsigned short);
	if (MAX_FN_LEN < len)		/* network-supplied length: must fit buff[] and gd_segment.fname[] */
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(5) ERR_DBOPNERR, 2, MAX_FN_LEN, fname, ENAMETOOLONG);
	buff[len] = 0;
	memcpy(buff, fname, len);
	if (!gtcmd_db_path_authorized((char *)buff, real_fn, &retlen))
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(4) ERR_DBPRIVERR, 2, len, fname);
	fname = (unsigned char *)real_fn;
	len = (unsigned short)retlen;
	STAT_FILE(real_fn, &stat_buf, status);
	if ((uint4)-1 == status)
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(5) ERR_DBOPNERR, 2, len, fname, errno);
	last = reglist;
	for (ptr = reglist ; ptr ; ptr = ptr->next)
	{
		if (is_gdid_stat_identical(&FILE_INFO(ptr->reg)->fileid, &stat_buf))
			break;
		last = ptr;
	}
	if (!ptr)
	{
		/* open region */
		ptr = (cm_region_head*)malloc(SIZEOF(*ptr));
		ptr->next = NULL;
		ptr->last = NULL;
		ptr->head.fl = ptr->head.bl = 0;
		SET_LATCH_GLOBAL(&ptr->head.latch, LOCK_AVAILABLE);
		if (!last)
			reglist = ptr;
		else
		{
			last->next = ptr;
			ptr->last = last;
		}
		mu_gv_cur_reg_init();
		ptr->reg = gv_cur_region;
		ptr->refcnt = 0;
		ptr->wakeup = 0;
		ptr->reg->open = FALSE;
		csa = &FILE_INFO(ptr->reg)->s_addrs;
		csa->now_crit = FALSE;
		csa->nl = (node_local_ptr_t)malloc(SIZEOF(node_local));
		assert(MAX_FN_LEN >= len);
		memcpy(ptr->reg->dyn.addr->fname, fname, len);
		ptr->reg->dyn.addr->fname_len = len;
		set_gdid_from_stat(&FILE_INFO(ptr->reg)->fileid, &stat_buf);
		ptr->reg_hash = (hash_table_umname *)malloc(SIZEOF(hash_table_umname));
		if (-1 != gethostname((char *)node, SIZEOF(node)))
		{	/* In case the nodename is in lower-case, convert it to upper-case. This is because
			 * region-names that start with a lower-case have special meaning in GT.M. See IS_STATSDB_REGNAME.
			 */
		 	tmp_ptr = node;
			do
			{
				ch = *tmp_ptr;
				if ('\0' == ch)
					break;
				*tmp_ptr++ = TOUPPER(ch);
			} while (TRUE);
			retlen = tmp_ptr - node;
			retlen = MIN(retlen, MAX_RN_LEN - 1);
			memcpy(ptr->reg->rname, node, retlen);

		} else
			retlen = 0;
		ptr->reg->rname[retlen] = ':';
		ptr->reg->rname_len = retlen + 1;
		gtcmd_cst_init(ptr);
	} else if (!ptr->reg->open)
	{
		gv_cur_region = ptr->reg;
		ptr->wakeup = 0;		/* Because going to reinit ctl->wakeups when open region */
		gtcmd_cst_init(ptr);
	} else
		gv_cur_region = ptr->reg;
	return ptr;
}
