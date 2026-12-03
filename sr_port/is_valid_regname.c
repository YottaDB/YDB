/****************************************************************
 *								*
 * Copyright (c) 2026 Fidelity National Information		*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include "gtm_string.h"
#include "gdsroot.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "cli.h"
#include "is_valid_regname.h"

GBLREF	gd_addr		*gd_header;

boolean_t is_valid_regname(char *parm_name)
{
	unsigned short	auto_what_len;
	char		auto_what_buff[GTM_PATH_MAX];
	int		idx;
	gd_region	*reg;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	auto_what_len = SIZEOF(auto_what_buff) - 1;
	if (cli_get_str(parm_name, auto_what_buff, &auto_what_len))
	{
		auto_what_buff[auto_what_len] = '\0';
		TAREF1(parm_str_len, 0) = (int)auto_what_len + 1;
		memcpy(TAREF1(parm_ary, 0), auto_what_buff, auto_what_len + 1);
		cli_strupper(auto_what_buff);
		if ((auto_what_len <= MAX_RN_LEN)
			&& (NULL == memchr(auto_what_buff, '/', auto_what_len))
			&& (NULL == memchr(auto_what_buff, '.', auto_what_len)))
		{
			if ((1 == auto_what_len) && ('*' == auto_what_buff[0]))
				return TRUE;	/* "*" is a region wildcard meaning "all regions" - treat as region */
			gvinit();
			if (NULL != gd_header)
			{
				for (idx = 0, reg = gd_header->regions;
						idx < (int)gd_header->n_regions; idx++, reg++)
				{
					if ((reg->rname_len == auto_what_len)
						&& (0 == memcmp(reg->rname, auto_what_buff, auto_what_len)))
					{
						return TRUE;
					}
				}
			}
		}
	}
	return FALSE;
}
