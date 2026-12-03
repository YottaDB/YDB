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
#ifndef CTRLC_HANDLER_DUMMY_H_INCLUDED
#define CTRLC_HANDLER_DUMMY_H_INCLUDED

#include "gtm_common_defs.h"
#include "mdef.h"
#include "gtm_signal.h"

void ctrlc_handler_dummy(int sig, siginfo_t *info, void *context);

#endif
