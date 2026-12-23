/****************************************************************
 *								*
 * Copyright (c) 2025-2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

/*
 * ------------------------------------------------------------------------------------------------------------
 * op_zyencode.c
 * ==============
 * Description:
 *	Main routine of ZYENCODE command.
 *
 * Arguments:
 *	Already op_zyencode_arg.c has saved all the inputs in zyencode_args and eglvnp.
 *
 * Return:
 *      none
 *
 * Side Effects:
 *	zyencode_args will be reset to 0 after each invocation.
 *
 * Notes:
 * ------------------------------------------------------------------------------------------------------------
 */
#include "mdef.h"

#include "mv_stent.h"
#include "gdsroot.h"
#include "gtm_facility.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "zyencode_zydecode_def.h"	/* for ARG1_LCL, ARG1_GBL, ARG2_LCL, and ARG2_GBL */
#include "op_zyencode_zydecode.h"	/* for zyencode_glvn_ptr */
#include "gvsub2str.h"
#include "mvalconv.h"
#include "stringpool.h"
#include "deferred_events_queue.h"
#include "format_targ_key.h"	/* for ISSUE_GVSUBOFLOW_ERROR */

GBLREF gd_region		*gv_cur_region;
GBLREF gv_key			*gv_currkey;
GBLREF gv_namehead		*gv_target;
GBLREF int			zyencode_args;
GBLREF zyencode_glvn_ptr	eglvnp;
GBLREF mv_stent			*mv_chain;
GBLREF ydb_string_t		zyencode_json;
GBLREF volatile int4		outofband;
#ifdef DEBUG
GBLREF lv_val			*active_lv;
#endif

error_def(ERR_GVIS);
error_def(ERR_REC2BIG);

STATICFNDCL	void			zyencode_chunk_key(unsigned long chunk, int key_end);
STATICFNDCL	unsigned long		zyencode_longest_chunk(unsigned long first, unsigned long last);
STATICFNDCL	boolean_t		zyencode_key_in_map(gd_binding *map);
STATICFNDCL	int			zyencode_chunk_key_too_long(unsigned long length, int rec_size);
STATICFNDCL	inline int		zyencode_chunk_count_too_long(unsigned long length, int rec_size);
STATICFNDCL	void			zyencode_spanreg_chunk_too_long(unsigned long length, gvname_info *gblp, int *rec_len,
								int *key_len);
STATICFNDCL	void			zyencode_issue_rec2big(int rec_len);

/* Add the chunk number "chunk" as a subscript to "gv_currkey", which has the destination key of ZYENCODE up to "key_end" */
STATICFNDEF void zyencode_chunk_key(unsigned long chunk, int key_end)
{
	unsigned char	buff[MAX_NUM_SIZE];
	mval		tmp_mval;

	tmp_mval.mvtype = MV_STR;
	tmp_mval.str.addr = (char *)buff;
	tmp_mval.str.len = SNPRINTF(tmp_mval.str.addr, MAX_NUM_SIZE, "%lu", chunk);
	gv_currkey->end = key_end;
	mval2subsc(&tmp_mval, gv_currkey, gv_cur_region->std_null_coll);
}

/* Return the chunk number from "first" to "last" whose subscript is the longest. A numeric subscript does not store trailing
 * zero digits, so the subscript of the last chunk number is not the longest if that number ends in 0 (for example, 120 is
 * stored as 12, and its subscript is shorter than that of 119). The chunk number before such a last chunk number ends in 9,
 * and has as many digits as any chunk number up to the last one, so return that one instead.
 */
STATICFNDEF unsigned long zyencode_longest_chunk(unsigned long first, unsigned long last)
{
	assert(first <= last);
	return ((0 == (last % 10)) && (first < last)) ? (last - 1) : last;
}

/* Return TRUE if the key in "gv_currkey" maps to the map entry "map" of the global directory. "map" has to be the map entry of
 * a key that is not after the key in "gv_currkey", as "gv_srch_map_linear()" searches only forward from "map".
 */
STATICFNDEF boolean_t zyencode_key_in_map(gd_binding *map)
{
	return (map == gv_srch_map_linear(map, (char *)&gv_currkey->base[0], gv_currkey->end - 1));
}

/* The global variable destination of ZYENCODE gets one node per chunk of the JSON string, with the chunk number as an added
 * subscript. "gv_currkey" has the destination key, which fits in the region (op_gvname() checked that), but the key with the
 * added subscript might not. Add the chunk number whose subscript is the longest (see "zyencode_longest_chunk()") to
 * "gv_currkey" and return 0 if that key fits in the region, after restoring "gv_currkey" to the destination key. If that key
 * does not fit, return its length and leave the chunk number in "gv_currkey", for the caller to issue GVSUBOFLOW for that key.
 */
STATICFNDEF int zyencode_chunk_key_too_long(unsigned long length, int rec_size)
{
	int		key_end, key_len;

	assert(0 < length);	/* yed_encode_json() returns a JSON object, which is at least "{}" */
	key_end = gv_currkey->end;
	zyencode_chunk_key(zyencode_longest_chunk(1, (length + rec_size - 1) / rec_size), key_end);
	key_len = gv_currkey->end + 1;
	if (key_len > gv_cur_region->max_key_size)
		return key_len;
	gv_currkey->end = key_end;
	gv_currkey->base[key_end] = KEY_DELIMITER;
	return 0;
}

/* The global variable destination node of ZYENCODE holds the number of chunks, so a record of the region must have
 * room for that number as well as for a chunk, and a maximum record size of 0 (which GDE allows) has room for no chunk at all.
 * Return 0 if the records fit, or else the length of the record that does not fit: the number of chunks, or a 1-byte chunk
 * if the maximum record size is 0.
 */
STATICFNDEF inline int zyencode_chunk_count_too_long(unsigned long length, int rec_size)
{
	int		count_len;
	unsigned char	buff[MAX_NUM_SIZE];

	assert(0 < length);	/* yed_encode_json() returns a JSON object, which is at least "{}" */
	if (0 == rec_size)
		return 1;
	count_len = SNPRINTF((char *)buff, MAX_NUM_SIZE, "%lu", (length + rec_size - 1) / rec_size);
	return (count_len > rec_size) ? count_len : 0;
}

/* Same checks as the above two functions, for a destination of ZYENCODE that spans multiple regions. Each chunk can map to a
 * different region in this case, and is as long as the maximum record size of that region. Chunk numbers that map to the same
 * map entry of the global directory are next to each other, and map to the same region, so this goes through the map entries
 * instead of through all chunks. For each map entry, bind the first chunk number to its region, find the last chunk number in
 * the map entry (a binary search if the rest of the JSON string does not fit in the map entry), and check the longest key of
 * those chunk numbers. The node that holds the number of chunks is in the region of the destination key. Set "*rec_len" and
 * "*key_len" to 0 if everything fits, after restoring "gv_currkey" and the region to those of the destination key. If not, set
 * "*rec_len" or "*key_len" to the length that does not fit, with "gv_currkey" and "gv_cur_region" set to the key and region
 * that the caller should report.
 */
STATICFNDEF void zyencode_spanreg_chunk_too_long(unsigned long length, gvname_info *gblp, int *rec_len, int *key_len)
{
	gd_binding	*map;
	int		count_len, key_end, rec_size;
	unsigned char	buff[MAX_NUM_SIZE];
	unsigned long	first, last, high, mid;
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(0 < length);	/* yed_encode_json() returns a JSON object, which is at least "{}" */
	*rec_len = *key_len = 0;
	key_end = gv_currkey->end;
	for (first = 1; ; first = last + 1)
	{
		zyencode_chunk_key(first, key_end);
		GV_BIND_SUBSNAME_FROM_GVNH_REG_IF_GVSPAN(gblp->s_gd_targ_gvnh_reg, gblp->s_gd_targ_addr, gv_currkey);
		map = TREF(gd_targ_map);
		rec_size = gv_cur_region->max_rec_size;
		if (0 == rec_size)
		{	/* No room for even a 1-byte chunk */
			*rec_len = 1;
			return;
		}
		last = first + (length - 1) / rec_size;	/* the last chunk, if the rest of the JSON string is in this region */
		zyencode_chunk_key(last, key_end);
		if (!zyencode_key_in_map(map))
		{	/* Find the last chunk number in "map". "first" is in "map" and "high" is not. */
			for (high = last, last = first; 1 < (high - last); )
			{
				mid = last + (high - last) / 2;
				zyencode_chunk_key(mid, key_end);
				if (zyencode_key_in_map(map))
					last = mid;
				else
					high = mid;
			}
		}
		zyencode_chunk_key(zyencode_longest_chunk(first, last), key_end);
		if ((gv_currkey->end + 1) > gv_cur_region->max_key_size)
		{
			*key_len = gv_currkey->end + 1;
			return;
		}
		if (length <= ((last - first + 1) * rec_size))
			break;
		length -= (last - first + 1) * rec_size;
	}
	gvname_env_restore(gblp);
	count_len = SNPRINTF((char *)buff, MAX_NUM_SIZE, "%lu", last);
	if (count_len > gv_cur_region->max_rec_size)
		*rec_len = count_len;
}

/* Issue REC2BIG for a record of length "rec_len" that does not fit in the region of the destination key in "gv_currkey" */
STATICFNDEF void zyencode_issue_rec2big(int rec_len)
{
	unsigned char	*end_buff, fmt_buff[MAX_ZWR_KEY_SZ];

	assert(rec_len > gv_cur_region->max_rec_size);
	assert(KEY_DELIMITER == gv_currkey->base[gv_currkey->end]);
	end_buff = format_targ_key(fmt_buff, ARRAYSIZE(fmt_buff), gv_currkey, TRUE);
	gv_currkey->end = 0;	/* to show the key is not valid */
	RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(10) ERR_REC2BIG, 4, rec_len, (int4)gv_cur_region->max_rec_size,
				REG_LEN_STR(gv_cur_region), ERR_GVIS, 2, end_buff - fmt_buff, fmt_buff);
}

void op_zyencode(void)
{
	boolean_t		is_base_var;
	gd_binding		*chunk_map;
	gvname_info		*gblp1, *gblp2;
	int			key_len, rec_len;
	int			key_end, dollardata_src, status, cnt_fmt = 0, cnt = 0, size = MAX_ZWR_KEY_SZ, rec_size;
	unsigned long		chunk_cnt, length;
	unsigned long long	len;
	lv_val			*dst_lv, *lv, *base_lv, *orig_lv, *src_lv;
	lvTree			*lvt;
	lvTreeNode		*node, *nodep[MAX_LVSUBSCRIPTS];
	mstr			opstr;
	mval			*value, *subsc, tmp_mval, temp_mv;
				/* Add 1 to name_buff for the '^' for globals */
	unsigned char		buff[MAX_ZWR_KEY_SZ], gv_buff[YDB_MAX_IDENT + 1], *ptr, *ptr2, *ptr_top, *end_buff;
	char			*format = "JSON", *address;
	ydb_buffer_t		variable, subscripts[YDB_MAX_SUBS];
#	ifdef DEBUG
	lv_val			*orig_active_lv;
#	endif
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	assert(MAX_STRLEN >= MAX_ZWR_KEY_SZ);
	assert ((zyencode_args == (ARG1_LCL | ARG2_LCL)) ||
		(zyencode_args == (ARG1_LCL | ARG2_GBL)) ||
		(zyencode_args == (ARG1_GBL | ARG2_LCL)) ||
		(zyencode_args == (ARG1_GBL | ARG2_GBL)));
	/* Need to protect value from stpgcol */
	PUSH_MV_STENT(MVST_MVAL);
	value = &mv_chain->mv_st_cont.mvs_mval;
	value->mvtype = 0; /* initialize mval in the M-stack in case stp_gcol gets called before value gets initialized below */
	gblp1 = eglvnp->gblp[IND1];
	gblp2 = eglvnp->gblp[IND2];
	DEBUG_ONLY(orig_active_lv = active_lv;)
	if (ARG2_IS_GBL(zyencode_args))
	{
		gvname_env_restore(gblp2);
		/* now $DATA will be done for gvn2. op_gvdata input parameters are set in the form of some GBLREF */
		op_gvdata(value);
		dollardata_src = MV_FORCE_INTD(value);
		if (0 == dollardata_src)
		{	/* NOOP - zyencode with empty unsubscripted source local variable */
			assert(orig_active_lv == active_lv);
			UNDO_ACTIVE_LV(actlv_op_zyencode1); /* kill "dst" and parents as applicable if $data(dst)=0 */
			if (ARG1_IS_GBL(zyencode_args))
				gvname_env_restore(gblp1);	/* store destination as naked indicator in gv_currkey */
			POP_MV_STENT();	/* value */
			zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_ZYENCODESRCUNDEF);
		}
		if (ARG1_IS_GBL(zyencode_args))
		{	/*==================== ZYENCODE ^gvn1=^gvn2 =====================*/
			zyencode_zydecode_desc_check(ERR_ZYENCODEDESC); /* will not proceed if one is descendant of another */
			/* Need to make sure the destination global reference is 30 subscripts or less, as this code
			 * adds a subscript level to the destination in order to support JSON string chunking.
			 */
			gvname_env_restore(gblp1);	/* change to IND1 for max subscript test */
			cnt = 0;
			ptr = (unsigned char *)&gv_currkey->base[gv_target->gvname.var_name.len + 1];
			ptr_top = (unsigned char *)gv_currkey->base + gv_currkey->end;
			for ( ; ptr < ptr_top; )
			{
				opstr.addr = (char *)buff;
				opstr.len = MAX_ZWR_KEY_SZ;
				ptr2 = gvsub2str(ptr, &opstr, FALSE);
				while (*ptr++)
					;	/* skip to start of next subscript */
				cnt++;
			}
			gvname_env_restore(gblp2);	/* change back to IND2 after max subscript test */
			if ((YDB_MAX_SUBS - 1) < cnt)
			{
				/* zyencode with too many subscripts in the destination global variable
				 * a subscript level is added to support JSON strings larger than 1 MiB
				 */
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				ENCODE_DECODE_NESTED_RTS_ERROR(YDB_ERR_MAXNRSUBSCRIPTS, ERR_ZYENCODEINCOMPL);
			}
			variable.buf_addr = (char *)gv_buff;
			variable.len_alloc = YDB_MAX_IDENT + 1;	/* 1 for the ^ */
			variable.buf_addr[0] = '^';	/* make sure yed_encode_json() knows it's a global */
			/* gv_target->gvname.var_name.len should never be bigger than YDB_MAX_IDENT, but we'll be extra safe */
			len = (gv_target->gvname.var_name.len < YDB_MAX_IDENT) ? gv_target->gvname.var_name.len : YDB_MAX_IDENT;
			memcpy(&variable.buf_addr[1], gv_target->gvname.var_name.addr, len);
			variable.len_used = gv_target->gvname.var_name.len + 1;	/* 1 for the ^ */
			cnt = 0;
			ptr = (unsigned char *)&gv_currkey->base[variable.len_used];
			ptr_top = (unsigned char *)gv_currkey->base + gv_currkey->end;
			for ( ; ptr < ptr_top; )
			{
				opstr.addr = (char *)buff;
				opstr.len = MAX_ZWR_KEY_SZ;
				ptr2 = gvsub2str(ptr, &opstr, FALSE);
				tmp_mval.mvtype = MV_STR;
				tmp_mval.str.addr = (char *)buff;
				tmp_mval.str.len = INTCAST(ptr2 - buff);
				YDB_MALLOC_BUFFER(&subscripts[cnt], tmp_mval.str.len);
				subscripts[cnt].len_used = tmp_mval.str.len;
				memcpy(subscripts[cnt++].buf_addr, tmp_mval.str.addr, tmp_mval.str.len);
				/* we have now copied the correctly transformed subscript for yed_encode_json() */
				while (*ptr++)
					;	/* skip to start of next subscript */
			}
			status = yed_encode_json(&variable, cnt, subscripts, format, &zyencode_json, TRUE);
			for (int i = 0; i < cnt; i++)	/* only yed_encode_json() reads the subscripts */
				YDB_FREE_BUFFER(&subscripts[i]);
			gvname_env_restore(gblp1);
			/* After a success, or for a job interrupt, $ZTIMEOUT, or SIGWINCH, a pending event is held for the next
			 * line, as acting on it here would restart the command. Any other event stopped the encode with its error,
			 * or came after the encode failed, so acting on it here issues its error.
			 */
			if (outofband && (YDB_OK != status) && !OUTOFBAND_HELD_DURING_ZYENCODE_ZYDECODE(outofband))
				async_action(FALSE);
			if (YDB_OK != status)
			{
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				ENCODE_DECODE_NESTED_RTS_ERROR(status, ERR_ZYENCODEINCOMPL);
			}
			key_end = gv_currkey->end;
			address = zyencode_json.address;
			length = zyencode_json.length;
			if (NULL != gblp1->s_gd_targ_gvnh_reg)
				zyencode_spanreg_chunk_too_long(length, gblp1, &rec_len, &key_len);
			else
			{
				rec_size = gv_cur_region->max_rec_size;
				rec_len = zyencode_chunk_count_too_long(length, rec_size);
				key_len = (0 != rec_len) ? 0 : zyencode_chunk_key_too_long(length, rec_size);
			}
			if ((0 != rec_len) || (0 != key_len))
			{	/* A record or the key of a chunk is too long, so store no chunk */
				system_free(zyencode_json.address);
				zyencode_json.address = NULL;	/* Need to set NULL to ensure no double free() can happen */
				zyencode_json.length = 0;
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				if (0 != rec_len)
					zyencode_issue_rec2big(rec_len);
				else
					ISSUE_GVSUBOFLOW_ERROR(gv_currkey, KEY_COMPLETE_TRUE, key_len, gv_cur_region->max_key_size,
								gv_cur_region);
			}
			chunk_cnt = 1;
			chunk_map = NULL;
			for (unsigned long remain = length; 0 != remain; remain -= value->str.len, chunk_cnt++)
			{
				tmp_mval.mvtype = MV_STR;
				tmp_mval.str.addr = (char *)buff;
				tmp_mval.str.len = SNPRINTF(tmp_mval.str.addr, MAX_NUM_SIZE, "%lu", chunk_cnt);
				mval2subsc(&tmp_mval, gv_currkey, gv_cur_region->std_null_coll);
				/* If the destination spans multiple regions, switch to the region that this chunk maps to.
				 * Chunks map to the region of the previous chunk until a chunk is past the map entry of the
				 * previous chunk.
				 */
				if ((NULL != gblp1->s_gd_targ_gvnh_reg) && ((NULL == chunk_map) || !zyencode_key_in_map(chunk_map)))
				{
					GV_BIND_SUBSNAME_FROM_GVNH_REG_IF_GVSPAN(gblp1->s_gd_targ_gvnh_reg,
											gblp1->s_gd_targ_addr, gv_currkey);
					chunk_map = TREF(gd_targ_map);
				}
				rec_size = gv_cur_region->max_rec_size;
				value->mvtype = MV_STR;
				value->str.len = (rec_size < length) ? rec_size : length;
				value->str.addr = address;
				op_gvput(value);
				gv_currkey->end = key_end;
				length -= value->str.len;
				address += value->str.len;
			}
			/* If the destination spans multiple regions, the last chunk can be in another region, so restore the key
			 * and the region of the destination node, which holds the number of chunks
			 */
			gvname_env_restore(gblp1);
			value->str.addr = (char *)buff;
			value->str.len = SNPRINTF(value->str.addr, MAX_NUM_SIZE, "%lu", --chunk_cnt);
			op_gvput(value);
			gvname_env_restore(gblp1);	/* naked indicator is restored into gv_currkey */
			/* yed_encode_json() allocated zyencode_json.address with the system malloc() and realloc() */
			system_free(zyencode_json.address);	/* free after we store the chunk number in op_gvput */
			zyencode_json.address = NULL;	/* Need to set NULL to ensure no double free() can happen */
			zyencode_json.length = 0;
		} else
		{	/*==================== ZYENCODE lvn1=^gvn2 =====================*/
			assert(ARG1_IS_LCL(zyencode_args));
			/* Need to make sure the destination local reference is 30 subscripts or less, as this code
			 * adds a subscript level to the destination in order to support JSON string chunking.
			 */
			assert(eglvnp->lclp[IND1]);
			if (!LV_IS_BASE_VAR(eglvnp->lclp[IND1]))
			{
				unsigned int	count = 0;

				lv = eglvnp->lclp[IND1];
				base_lv = LV_GET_BASE_VAR(lv);
				while (lv != base_lv)
				{
					lvt = LV_GET_PARENT_TREE(lv);
					lv = (lv_val *)LVT_PARENT(lvt);
					count++;
				}
				if ((YDB_MAX_SUBS - 1) < count)
				{
					/* zyencode with too many subscripts in the destination global variable
					 * a subscript level is added to support JSON strings larger than 1 MiB
					 */
					assert(orig_active_lv == active_lv);
					/* kill "dst" and parents as applicable if $data(dst)=0 */
					UNDO_ACTIVE_LV(actlv_op_zyencode1);
					POP_MV_STENT();	/* value */
					zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
					ENCODE_DECODE_NESTED_RTS_ERROR(YDB_ERR_MAXNRSUBSCRIPTS, ERR_ZYENCODEINCOMPL);
				}
			}
			/* At this time gv_currkey already points to gblp2 */
			/* Need to protect subsc created from global variable subscripts from stpgcol */
			PUSH_MV_STENT(MVST_MVAL);
			subsc = &mv_chain->mv_st_cont.mvs_mval;
			subsc->mvtype = 0; /* initialize mval in the M-stack in case stp_gcol gets called before it is set below */
			variable.buf_addr = (char *)gv_buff;
			variable.len_alloc = YDB_MAX_IDENT + 1;	/* 1 for the ^ */
			variable.buf_addr[0] = '^';	/* make sure yed_encode_json() knows it's a global */
			/* gv_target->gvname.var_name.len should never be bigger than YDB_MAX_IDENT, but we'll be extra safe */
			len = (gv_target->gvname.var_name.len < YDB_MAX_IDENT) ? gv_target->gvname.var_name.len : YDB_MAX_IDENT;
			memcpy(&variable.buf_addr[1], gv_target->gvname.var_name.addr, len);
			variable.len_used = gv_target->gvname.var_name.len + 1;	/* 1 for the ^ */
			cnt = 0;
			ptr = (unsigned char *)&gv_currkey->base[variable.len_used];
			ptr_top = (unsigned char *)gv_currkey->base + gv_currkey->end;
			for ( ; ptr < ptr_top; )
			{
				opstr.addr = (char *)buff;
				opstr.len = MAX_ZWR_KEY_SZ;
				ptr2 = gvsub2str(ptr, &opstr, FALSE);
				tmp_mval.mvtype = MV_STR;
				tmp_mval.str.addr = (char *)buff;
				tmp_mval.str.len = INTCAST(ptr2 - buff);
				YDB_MALLOC_BUFFER(&subscripts[cnt], tmp_mval.str.len);
				subscripts[cnt].len_used = tmp_mval.str.len;
				memcpy(subscripts[cnt++].buf_addr, tmp_mval.str.addr, tmp_mval.str.len);
				/* we have now copied the correctly transformed subscript for yed_encode_json() */
				while (*ptr++)
					;	/* skip to start of next subscript */
			}
			status = yed_encode_json(&variable, cnt, subscripts, format, &zyencode_json, TRUE);
			for (int i = 0; i < cnt; i++)	/* only yed_encode_json() reads the subscripts */
				YDB_FREE_BUFFER(&subscripts[i]);
			gvname_env_restore(gblp2);	/* naked indicator is restored into gv_currkey */
			/* After a success, or for a job interrupt, $ZTIMEOUT, or SIGWINCH, a pending event is held for the next
			 * line, as acting on it here would restart the command. Any other event stopped the encode with its error,
			 * or came after the encode failed, so acting on it here issues its error.
			 */
			if (outofband && (YDB_OK != status) && !OUTOFBAND_HELD_DURING_ZYENCODE_ZYDECODE(outofband))
				async_action(FALSE);
			if (YDB_OK != status)
			{
				UNDO_ACTIVE_LV(actlv_op_zyencode2); /* kill "dst" and parents as applicable if $data(dst)=0 */
				POP_MV_STENT();	/* subsc */
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				ENCODE_DECODE_NESTED_RTS_ERROR(status, ERR_ZYENCODEINCOMPL);
			}
			assert(eglvnp->lclp[IND1]);
			dst_lv = eglvnp->lclp[IND1];
			orig_lv = dst_lv;
			is_base_var = LV_IS_BASE_VAR(dst_lv);
			base_lv = !is_base_var ? LV_GET_BASE_VAR(dst_lv) : dst_lv;
			address = zyencode_json.address;
			length = zyencode_json.length;
			cnt = 1;
			for (unsigned long remain = length; 0 != remain; remain -= value->str.len, cnt++)
			{
				subsc->mvtype = MV_STR;
				subsc->str.addr = (char *)buff;
				subsc->str.len = SNPRINTF(subsc->str.addr, MAX_NUM_SIZE, "%d", cnt);
				s2pool(&subsc->str);
				dst_lv = op_putindx(VARLSTCNT(2) orig_lv, subsc);
				value->mvtype = MV_STR;
				value->str.len = (YDB_MAX_STR < length) ? YDB_MAX_STR : length;
				value->str.addr = address;
				/* Copy the chunk to the string pool before storing it in the node. The handling of an error from
				 * s2pool() frees zyencode_json.address, and the node must not be left pointing into it.
				 */
				s2pool(&value->str);
				dst_lv->v = *value;
				length -= value->str.len;
				address += value->str.len;
			}
			/* yed_encode_json() allocated zyencode_json.address with the system malloc() and realloc() */
			system_free(zyencode_json.address);
			zyencode_json.address = NULL;	/* Need to set NULL to ensure no double free() can happen */
			zyencode_json.length = 0;
			ENSURE_STP_FREE_SPACE(MAX_NUM_SIZE);
			orig_lv->v.str.addr = (char *)stringpool.free;
			orig_lv->v.str.len = SNPRINTF(orig_lv->v.str.addr, MAX_NUM_SIZE, "%d", --cnt);
			stringpool.free += orig_lv->v.str.len;
			assert(stringpool.free >= stringpool.base);
			assert(stringpool.free <= stringpool.top);
			orig_lv->v.mvtype = MV_STR;
			MV_FORCE_NUMD(&orig_lv->v);
			gvname_env_restore(gblp2);	/* naked indicator is restored into gv_currkey */
			POP_MV_STENT();     /* subsc */
		}
	} else
	{	/* source is local */
		src_lv = eglvnp->lclp[IND2];
		op_fndata(src_lv, &tmp_mval);
		dollardata_src = MV_FORCE_INTD(&tmp_mval);
		if (0 == dollardata_src)
		{	/* NOOP - zyencode with empty unsubscripted source local variable */
			assert(orig_active_lv == active_lv);
			UNDO_ACTIVE_LV(actlv_op_zyencode1); /* kill "dst" and parents as applicable if $data(dst)=0 */
			POP_MV_STENT();	/* value */
			zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(1) ERR_ZYENCODESRCUNDEF);
		}
		if (ARG1_IS_LCL(zyencode_args))
		{	/*==================== ZYENCODE lvn1=lvn2 =====================*/
			zyencode_zydecode_desc_check(ERR_ZYENCODEDESC); /* will not proceed if one is descendant of another */
			/* Need to make sure the destination local reference is 30 subscripts or less, as this code
			 * adds a subscript level to the destination in order to support JSON string chunking.
			 */
			assert(eglvnp->lclp[IND1]);
			if (!LV_IS_BASE_VAR(eglvnp->lclp[IND1]))
			{
				unsigned int	count = 0;

				lv = eglvnp->lclp[IND1];
				base_lv = LV_GET_BASE_VAR(lv);
				while (lv != base_lv)
				{
					lvt = LV_GET_PARENT_TREE(lv);
					lv = (lv_val *)LVT_PARENT(lvt);
					count++;
				}
				if ((YDB_MAX_SUBS - 1) < count)
				{
					/* zyencode with too many subscripts in the destination global variable
					 * a subscript level is added to support JSON strings larger than 1 MiB
					 */
					assert(orig_active_lv == active_lv);
					/* kill "dst" and parents as applicable if $data(dst)=0 */
					UNDO_ACTIVE_LV(actlv_op_zyencode1);
					POP_MV_STENT();	/* value */
					zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
					ENCODE_DECODE_NESTED_RTS_ERROR(YDB_ERR_MAXNRSUBSCRIPTS, ERR_ZYENCODEINCOMPL);
				}
			}
			PUSH_MV_STENT(MVST_MVAL);
			subsc = &mv_chain->mv_st_cont.mvs_mval;
			subsc->mvtype = 0; /* initialize mval in the M-stack in case stp_gcol gets called before it is set below */
			assert(eglvnp->lclp[IND2]);
			lv = eglvnp->lclp[IND2];
			is_base_var = LV_IS_BASE_VAR(lv);
			base_lv = !is_base_var ? LV_GET_BASE_VAR(lv) : lv;
			while (lv != base_lv)
			{
				assert(!LV_IS_BASE_VAR(lv));
				nodep[cnt_fmt++] = (lvTreeNode *)lv;
				lvt = LV_GET_PARENT_TREE(lv);
				assert(NULL != lvt);
				assert(lvt->base_lv == base_lv);
				lv = (lv_val *)LVT_PARENT(lvt);
				assert(NULL != lv);
			}
			end_buff = format_lvname(base_lv, buff, size);
			/* the variable was indirect, and was not found in the frame's l_symtab, so scan curr_symval to find it */
			if (buff == end_buff)
				FIND_INDIRECT_SYMBOL_NAME(base_lv, buff, end_buff);
			*end_buff = '\0';
			YDB_STRING_TO_BUFFER((char *)buff, &variable);
			/* MV_FORCE_STRD() of a numeric subscript needs up to MAX_NUM_SIZE bytes of the stringpool. Get that
			 * space for all of them now, so that a garbage collection, and a STPCRIT error from it, cannot happen
			 * after a subscript is allocated.
			 */
			ENSURE_STP_FREE_SPACE(cnt_fmt * MAX_NUM_SIZE);
			for (cnt = cnt_fmt - 1; cnt >= 0; cnt--)
			{
				node = nodep[cnt];
				/* Get node key into "temp_mv" depending on the structure type of "node" */
				LV_NODE_GET_KEY(node, &temp_mv);
				MV_FORCE_STRD(&temp_mv);
				YDB_MALLOC_BUFFER(&subscripts[cnt_fmt - 1 - cnt], temp_mv.str.len);
				subscripts[cnt_fmt - 1 - cnt].len_used = temp_mv.str.len;
				memcpy(subscripts[cnt_fmt - 1 - cnt].buf_addr, temp_mv.str.addr, temp_mv.str.len);
				/* we have now copied the subscript for yed_encode_json() */
			}
			status = yed_encode_json(&variable, cnt_fmt, subscripts, format, &zyencode_json, TRUE);
			for (int i = 0; i < cnt_fmt; i++)	/* only yed_encode_json() reads the subscripts */
				YDB_FREE_BUFFER(&subscripts[i]);
			/* After a success, or for a job interrupt, $ZTIMEOUT, or SIGWINCH, a pending event is held for the next
			 * line, as acting on it here would restart the command. Any other event stopped the encode with its error,
			 * or came after the encode failed, so acting on it here issues its error.
			 */
			if (outofband && (YDB_OK != status) && !OUTOFBAND_HELD_DURING_ZYENCODE_ZYDECODE(outofband))
				async_action(FALSE);
			if (YDB_OK != status)
			{
				UNDO_ACTIVE_LV(actlv_op_zyencode2); /* kill "dst" and parents as applicable if $data(dst)=0 */
				POP_MV_STENT();	/* subsc */
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				ENCODE_DECODE_NESTED_RTS_ERROR(status, ERR_ZYENCODEINCOMPL);
			}
			dst_lv = eglvnp->lclp[IND1];
			orig_lv = dst_lv;
			is_base_var = LV_IS_BASE_VAR(dst_lv);
			base_lv = !is_base_var ? LV_GET_BASE_VAR(dst_lv) : dst_lv;
			address = zyencode_json.address;
			length = zyencode_json.length;
			cnt = 1;
			for (unsigned long remain = length; 0 != remain; remain -= value->str.len, cnt++)
			{
				subsc->mvtype = MV_STR;
				subsc->str.addr = (char *)buff;
				subsc->str.len = SNPRINTF(subsc->str.addr, MAX_NUM_SIZE, "%d", cnt);
				s2pool(&subsc->str);
				dst_lv = op_putindx(VARLSTCNT(2) orig_lv, subsc);
				value->mvtype = MV_STR;
				value->str.len = (YDB_MAX_STR < length) ? YDB_MAX_STR : length;
				value->str.addr = address;
				/* Copy the chunk to the string pool before storing it in the node. The handling of an error from
				 * s2pool() frees zyencode_json.address, and the node must not be left pointing into it.
				 */
				s2pool(&value->str);
				dst_lv->v = *value;
				length -= value->str.len;
				address += value->str.len;
			}
			/* yed_encode_json() allocated zyencode_json.address with the system malloc() and realloc() */
			system_free(zyencode_json.address);
			zyencode_json.address = NULL;	/* Need to set NULL to ensure no double free() can happen */
			zyencode_json.length = 0;
			ENSURE_STP_FREE_SPACE(MAX_NUM_SIZE);
			orig_lv->v.str.addr = (char *)stringpool.free;
			orig_lv->v.str.len = SNPRINTF(orig_lv->v.str.addr, MAX_NUM_SIZE, "%d", --cnt);
			stringpool.free += orig_lv->v.str.len;
			assert(stringpool.free >= stringpool.base);
			assert(stringpool.free <= stringpool.top);
			orig_lv->v.mvtype = MV_STR;
			MV_FORCE_NUMD(&orig_lv->v);
			POP_MV_STENT();     /* subsc */
		} else
		{	/*==================== ZYENCODE ^gvn1=lvn2 =====================*/
			assert(ARG1_IS_GBL(zyencode_args) && ARG2_IS_LCL(zyencode_args));
			/* Need to make sure the destination global reference is 30 subscripts or less, as this code
			 * adds a subscript level to the destination in order to support JSON string chunking.
			 */
			gvname_env_restore(gblp1);
			cnt = 0;
			ptr = (unsigned char *)&gv_currkey->base[gv_target->gvname.var_name.len + 1];
			ptr_top = (unsigned char *)gv_currkey->base + gv_currkey->end;
			for ( ; ptr < ptr_top; )
			{
				opstr.addr = (char *)buff;
				opstr.len = MAX_ZWR_KEY_SZ;
				ptr2 = gvsub2str(ptr, &opstr, FALSE);
				while (*ptr++)
					;	/* skip to start of next subscript */
				cnt++;
			}
			if ((YDB_MAX_SUBS - 1) < cnt)
			{
				/* zyencode with too many subscripts in the destination global variable
				 * a subscript level is added to support JSON strings larger than 1 MiB
				 */
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				ENCODE_DECODE_NESTED_RTS_ERROR(YDB_ERR_MAXNRSUBSCRIPTS, ERR_ZYENCODEINCOMPL);
			}
			assert(eglvnp->lclp[IND2]);
			lv = eglvnp->lclp[IND2];
			is_base_var = LV_IS_BASE_VAR(lv);
			base_lv = !is_base_var ? LV_GET_BASE_VAR(lv) : lv;
			while (lv != base_lv)
			{
				assert(!LV_IS_BASE_VAR(lv));
				nodep[cnt_fmt++] = (lvTreeNode *)lv;
				lvt = LV_GET_PARENT_TREE(lv);
				assert(NULL != lvt);
				assert(lvt->base_lv == base_lv);
				lv = (lv_val *)LVT_PARENT(lvt);
				assert(NULL != lv);
			}
			end_buff = format_lvname(base_lv, buff, size);
			/* the variable was indirect, and was not found in the frame's l_symtab, so scan curr_symval to find it */
			if (buff == end_buff)
				FIND_INDIRECT_SYMBOL_NAME(base_lv, buff, end_buff);
			*end_buff = '\0';
			YDB_STRING_TO_BUFFER((char *)buff, &variable);
			/* MV_FORCE_STRD() of a numeric subscript needs up to MAX_NUM_SIZE bytes of the stringpool. Get that
			 * space for all of them now, so that a garbage collection, and a STPCRIT error from it, cannot happen
			 * after a subscript is allocated.
			 */
			ENSURE_STP_FREE_SPACE(cnt_fmt * MAX_NUM_SIZE);
			for (cnt = cnt_fmt - 1; cnt >= 0; cnt--)
			{
				node = nodep[cnt];
				/* Get node key into "temp_mv" depending on the structure type of "node" */
				LV_NODE_GET_KEY(node, &temp_mv);
				MV_FORCE_STRD(&temp_mv);
				YDB_MALLOC_BUFFER(&subscripts[cnt_fmt - 1 - cnt], temp_mv.str.len);
				subscripts[cnt_fmt - 1 - cnt].len_used = temp_mv.str.len;
				memcpy(subscripts[cnt_fmt - 1 - cnt].buf_addr, temp_mv.str.addr, temp_mv.str.len);
				/* we have now copied the subscript for yed_encode_json() */
			}
			status = yed_encode_json(&variable, cnt_fmt, subscripts, format, &zyencode_json, TRUE);
			for (int i = 0; i < cnt_fmt; i++)	/* only yed_encode_json() reads the subscripts */
				YDB_FREE_BUFFER(&subscripts[i]);
			/* After a success, or for a job interrupt, $ZTIMEOUT, or SIGWINCH, a pending event is held for the next
			 * line, as acting on it here would restart the command. Any other event stopped the encode with its error,
			 * or came after the encode failed, so acting on it here issues its error.
			 */
			if (outofband && (YDB_OK != status) && !OUTOFBAND_HELD_DURING_ZYENCODE_ZYDECODE(outofband))
				async_action(FALSE);
			if (YDB_OK != status)
			{
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				ENCODE_DECODE_NESTED_RTS_ERROR(status, ERR_ZYENCODEINCOMPL);
			}
			key_end = gv_currkey->end;
			address = zyencode_json.address;
			length = zyencode_json.length;
			if (NULL != gblp1->s_gd_targ_gvnh_reg)
				zyencode_spanreg_chunk_too_long(length, gblp1, &rec_len, &key_len);
			else
			{
				rec_size = gv_cur_region->max_rec_size;
				rec_len = zyencode_chunk_count_too_long(length, rec_size);
				key_len = (0 != rec_len) ? 0 : zyencode_chunk_key_too_long(length, rec_size);
			}
			if ((0 != rec_len) || (0 != key_len))
			{	/* A record or the key of a chunk is too long, so store no chunk */
				system_free(zyencode_json.address);
				zyencode_json.address = NULL;	/* Need to set NULL to ensure no double free() can happen */
				zyencode_json.length = 0;
				POP_MV_STENT();	/* value */
				zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
				if (0 != rec_len)
					zyencode_issue_rec2big(rec_len);
				else
					ISSUE_GVSUBOFLOW_ERROR(gv_currkey, KEY_COMPLETE_TRUE, key_len, gv_cur_region->max_key_size,
								gv_cur_region);
			}
			chunk_cnt = 1;
			chunk_map = NULL;
			for (unsigned long remain = length; 0 != remain; remain -= value->str.len, chunk_cnt++)
			{
				tmp_mval.mvtype = MV_STR;
				tmp_mval.str.addr = (char *)buff;
				tmp_mval.str.len = SNPRINTF(tmp_mval.str.addr, MAX_NUM_SIZE, "%lu", chunk_cnt);
				mval2subsc(&tmp_mval, gv_currkey, gv_cur_region->std_null_coll);
				/* If the destination spans multiple regions, switch to the region that this chunk maps to.
				 * Chunks map to the region of the previous chunk until a chunk is past the map entry of the
				 * previous chunk.
				 */
				if ((NULL != gblp1->s_gd_targ_gvnh_reg) && ((NULL == chunk_map) || !zyencode_key_in_map(chunk_map)))
				{
					GV_BIND_SUBSNAME_FROM_GVNH_REG_IF_GVSPAN(gblp1->s_gd_targ_gvnh_reg,
											gblp1->s_gd_targ_addr, gv_currkey);
					chunk_map = TREF(gd_targ_map);
				}
				rec_size = gv_cur_region->max_rec_size;
				value->mvtype = MV_STR;
				value->str.len = (rec_size < length) ? rec_size : length;
				value->str.addr = address;
				op_gvput(value);
				gv_currkey->end = key_end;
				length -= value->str.len;
				address += value->str.len;
			}
			/* If the destination spans multiple regions, the last chunk can be in another region, so restore the key
			 * and the region of the destination node, which holds the number of chunks
			 */
			gvname_env_restore(gblp1);
			value->str.addr = (char *)buff;
			value->str.len = SNPRINTF(value->str.addr, MAX_NUM_SIZE, "%lu", --chunk_cnt);
			op_gvput(value);
			gvname_env_restore(gblp1);	/* store destination as naked indicator in gv_currkey */
			/* yed_encode_json() allocated zyencode_json.address with the system malloc() and realloc() */
			system_free(zyencode_json.address);	/* free after we store the chunk number in op_gvput */
			zyencode_json.address = NULL;	/* Need to set NULL to ensure no double free() can happen */
			zyencode_json.length = 0;
		}
	}
	POP_MV_STENT();	/* value */
	zyencode_args = 0;	/* Must reset to zero to reuse zyencode */
}
