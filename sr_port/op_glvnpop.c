/****************************************************************
 *								*
 * Copyright 2012 Fidelity Information Services, Inc		*
 *								*
 * Copyright (c) 2018-2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"

#include "lv_val.h"
#include "toktyp.h"
#include "compiler.h"
#include "opcode.h"
#include "indir_enum.h"
#include "cache.h"
#include "op.h"
#include "valid_mname.h"
#include "gtm_string.h"
#include "cachectl.h"
#include "gtm_text_alloc.h"
#include "callg.h"
#include "mdq.h"
#include "stack_frame.h"
#include "stringpool.h"
#include "mv_stent.h"
#include "min_max.h"
#include "glvn_pool.h"

void op_glvnpop(uint4 indx)
{
	glvn_pool_entry		*slot;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	slot = &(TREF(glvn_pool_ptr))->slot[indx];
	/* Pop only a slot that is still in the pool. The mval_top of a popped slot is stale, and popping to it can drop the
	 * mvals of a slot that is still in use, such as a slot of the frame that an indirect frame runs in.
	 */
	assert(indx < (TREF(glvn_pool_ptr))->top);
	assert(slot->mval_top <= (TREF(glvn_pool_ptr))->mval_top);	/* a pop never moves mval_top up */
	(TREF(glvn_pool_ptr))->top = indx;
	(TREF(glvn_pool_ptr))->mval_top = slot->mval_top;
}
