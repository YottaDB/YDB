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

#include "gtm_signal.h"

#include "mlkdef.h"
#include "error.h"
#include "cmidef.h"
#include "lke.h"
#include "have_crit.h"

GBLREF	VSIG_ATOMIC_T util_interrupt;

void lke_ctrlc_handler(int sig, siginfo_t *info, void *context)
{
	util_interrupt = 1;
}
