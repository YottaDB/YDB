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

#ifndef IS_VALID_REGNAME_H_INCLUDED
#define IS_VALID_REGNAME_H_INCLUDED

#define WHATREG		((NULL == TAREF1(parm_ary, 0)) ? "WHATREG" : "WHAT")
#define WHATFILE		((NULL == TAREF1(parm_ary, 0)) ? "WHATFILE" : "WHAT")

boolean_t is_valid_regname(char *parm_name);

#endif /* IS_VALID_REGNAME_H_INCLUDED */
