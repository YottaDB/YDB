/****************************************************************
 *								*
 *	Copyright 2001, 2009 Fidelity Information Services, Inc	*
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

#include <signal.h>
#include <errno.h>

#include "gtm_string.h"
#include "gtm_stdio.h"
#include "cli.h"
#include "util.h"
#include "mupip_exit.h"
#include "mupip_stop.h"
#include "mu_signal_process.h"
#include "send_msg.h"

GBLREF uint4	process_id;

void mu_signal_process(char *command, int signal)
{
	unsigned short	slen;
	int		len, toprocess_id, save_errno;
	qw_num		pid;
	char		buff[256];
	error_def(ERR_MUPCLIERR);
	error_def(ERR_MUPIPSIG);

	slen = SIZEOF(buff);
	if (!cli_get_str("ID", buff, &slen))
		mupip_exit(ERR_MUPCLIERR);
	len = slen;
	/* A number with more than MAX_DIGITS_IN_INT digits is too big to be a process id, so treat it like 0, which is an error.
	 * A number with at most that many digits does not overflow "pid".
	 */
	pid = (MAX_DIGITS_IN_INT >= len) ? asc2l((uchar_ptr_t)buff, len) : 0;
	if ((qw_num)-1 == pid)
	{
		util_out_print("Error converting !AD to a number", FLUSH, len, buff);
		mupip_exit(ERR_MUPCLIERR);
	} else if ((0 == pid) || (MAXPOSINT4 < pid))
	{	/* An empty string (for example an empty reply to the "ID: " prompt) is converted to 0. Do not call "kill" with a
		 * pid of 0, as that signals every process in the process group of the caller.
		 */
		util_out_print("!AD needs a process id from 1 to !UL", FLUSH, LEN_AND_STR(command), MAXPOSINT4);
		mupip_exit(ERR_MUPCLIERR);
	} else
	{
		toprocess_id = (int)pid;
		if (-1 == kill(toprocess_id, signal))
		{
			save_errno = errno;
			util_out_print("Error issuing !AD to process !UL: !AZ", FLUSH,
				       LEN_AND_STR(command), toprocess_id, STRERROR(save_errno));
		} else
		{
			util_out_print("!AD issued to process !UL", FLUSH, LEN_AND_STR(command), toprocess_id);
			if (!MEMCMP_LIT(command, STOP_STR))
			{
				send_msg(VARLSTCNT(9) ERR_MUPIPSIG, 7, LEN_AND_STR(command), signal, process_id, process_id,
					 toprocess_id, toprocess_id);
			}
		}
	}
	return;
}
