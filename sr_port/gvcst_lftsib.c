/****************************************************************
 *								*
 * Copyright (c) 2001-2023 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 * Copyright (c) 2017-2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"
#include "cdb_sc.h"
#include "gdsroot.h"
#include "gdsblk.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "copy.h"
#include "tp.h"

/* Include prototypes */
#include "t_qread.h"
#include "gvcst_protos.h"	/* for gvcst_search_blk,gvcst_lftsib prototype */
#include "wbox_test_init.h"

#ifdef DEBUG
STATICDEF boolean_t	wbox_child_zero_done;	/* WBTEST_LFTSIB_CHILD_ZERO fires only once per process */
#endif

/* WARNING:	assumes that the search history for the current target is in gv_target.hist */

GBLREF sgmnt_addrs	*cs_addrs;
GBLREF gv_namehead	*gv_target;
GBLREF gv_key		*gv_currkey;
GBLREF unsigned char	rdfail_detail;
GBLREF srch_blk_status	*first_tp_srch_status;	/* overriding value of srch_blk_status given by t_qread in case of TP */
GBLREF unsigned int	t_tries;

enum cdb_sc	gvcst_lftsib(srch_hist *full_hist)
{
	srch_blk_status *old, *new, *old_base, *new_base;
	rec_hdr_ptr_t	rp;
	unsigned short	rec_size;
	enum cdb_sc	ret_val;
	block_id	blk;
	DEBUG_ONLY(block_id	wbox_read_blk;)
	unsigned short	rtop, temp_short;
	sm_uc_ptr_t	buffer_address, bp;
	int4		cycle;
	boolean_t	long_blk_id;

	new_base = &full_hist->h[0];
	old = old_base = &gv_target->hist.h[0];
	long_blk_id = IS_64_BLK_ID(old->buffaddr);
	for (;;)
	{
		buffer_address = old->buffaddr;
		/* Before using "bh->prev_rec", make sure prev_rec.match & prev_rec.offset are initialized if needed.
		 * If leaf level block, then it is guaranteed to be initialized as part of the "gvcst_search" call above.
		 * If not a leaf level block, it is guaranteed to be initialized as part of the "gvcst_search_blk" call below.
		 */
		ASSERT_PREV_REC_INITIALIZED(old->prev_rec);
		temp_short = old->prev_rec.offset;
		if (temp_short > 0)
			break;
		old++;
		if (0 == old->blk_num)
			return cdb_sc_endtree;
		if (old->cr && (old->blk_num != old->cr->blk))
		{
			assert(CDB_STAGNATE > t_tries);
			return cdb_sc_lostcr;
		}
		if (cdb_sc_normal != (ret_val = gvcst_search_blk(gv_currkey, old)))
			return ret_val;
	}
	/* old now points to the first block which had a non-zero prev_rec.offset */
	new = new_base + (old - old_base + 1);
	full_hist->depth = (uint4)(old - old_base);
	(new--)->blk_num = 0;
	new->blk_num = old->blk_num;
	new->tn = old->tn;
	new->cse = NULL;
	new->first_tp_srch_status = old->first_tp_srch_status;
	assert(new->level == old->level);
	assert(new->blk_target == old->blk_target);
	new->buffaddr = old->buffaddr;
	ASSERT_PREV_REC_INITIALIZED(old->prev_rec);
	new->curr_rec = old->prev_rec;
	new->cycle = old->cycle;
	new->cr = old->cr;
	temp_short = new->curr_rec.offset;
	rp = (rec_hdr_ptr_t)(temp_short + new->buffaddr);
	GET_USHORT(rec_size, &rp->rsiz);
	rtop = temp_short + rec_size;
	if (((blk_hdr_ptr_t)new->buffaddr)->bsiz < rtop)
		return cdb_sc_rmisalign;
	bp = new->buffaddr;
	while (--new >= new_base)
	{
		--old;
		long_blk_id = IS_64_BLK_ID(bp);
		READ_BLK_ID(long_blk_id, &blk, bp + rtop - SIZEOF_BLK_ID(long_blk_id));
#		ifdef DEBUG
		wbox_read_blk = blk;
		if (WBTEST_ENABLED(WBTEST_LFTSIB_CHILD_ZERO) && (gv_target != cs_addrs->dir_tree) && !wbox_child_zero_done)
		{
			wbox_child_zero_done = TRUE;
			blk = 0;
		}
#		endif
		if (IS_INVALID_CHILD_BLK(blk))
		{
			assert(CDB_STAGNATE > t_tries);
			return cdb_sc_blknumerr;
		}
		new->tn = cs_addrs->ti->curr_tn;
		new->cse = NULL;
		if (NULL == (buffer_address = t_qread(DEBUG_ONLY(wbox_read_blk) PRO_ONLY(blk), &new->cycle, &new->cr)))
			return((enum cdb_sc)rdfail_detail);
		long_blk_id = IS_64_BLK_ID(old->buffaddr);
		new->first_tp_srch_status = first_tp_srch_status;
		assert(new->level == old->level);
		assert(new->blk_target == old->blk_target);
		new->blk_num = blk;
		new->buffaddr = buffer_address;
		bp = new->buffaddr;
		rtop = ((blk_hdr_ptr_t)new->buffaddr)->bsiz;
	}
	return cdb_sc_normal;
}
