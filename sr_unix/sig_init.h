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
#ifndef SIG_INIT_H_INCLUDED
#define SIG_INIT_H_INCLUDED

#include "gtm_signal.h"

void	sig_init(gtm_siginfo_handler_t signal_handler, gtm_siginfo_handler_t ctrlc_handler,
			gtm_siginfo_handler_t suspsig_handler, gtm_siginfo_handler_t continue_handler);
void	null_handler(int sig, siginfo_t *info, void *context);

#endif
