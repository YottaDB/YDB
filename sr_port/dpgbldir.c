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

#include "gtm_string.h"
#include "gtm_ctype.h"
#include "gdsroot.h"
#include "gdsblk.h"
#include "gtm_facility.h"
#include "fileinfo.h"
#include "gdsbt.h"
#include "gdsfhead.h"
#include "gbldirnam.h"
#include "hashtab_umname.h"
#include "iosize.h"
#include "dpgbldir.h"
#include "filestruct.h"
#include "aio_shim.h"
#include "gtmio.h"
#include "dpgbldir_sysops.h"
#include "targ_alloc.h"
#include "gtm_logicals.h"
#include "zshow.h"
#include "gtm_caseconv.h"

GBLREF	gd_addr		*gd_header;
GBLREF	gv_namehead	*gv_target_list;

LITREF	char gde_labels[GDE_LABEL_NUM][GDE_LABEL_SIZE];

GBLDEF gdr_name	*gdr_name_head;
GBLDEF gd_addr	*gd_addr_head;

error_def(ERR_GDINVALID);
error_def(ERR_ZGBLDIRACC);

#define GLD_SECT_OUT_BND(OFFSET, CNT, ELEM_SIZ, CONTENT_SIZ)	/* check section -  */\
	(((UINTPTR_T)OFFSET < sizeof(gd_addr)) || ((UINTPTR_T)(OFFSET) > (UINTPTR_T)CONTENT_SIZ)				\
		|| ((UINTPTR_T)(CNT) > (((UINTPTR_T)CONTENT_SIZ - (UINTPTR_T)(OFFSET)) / (UINTPTR_T)(ELEM_SIZ))))		\

#define ZGBLDIR_FAIL(FPTR, SPAN_ARRY, TEXT)									\
MBSTART {	/* problem loading a .gld   */			\
	free(header);												\
	if (NULL != SPAN_ARRY)											\
		free(SPAN_ARRY);										\
	if (FPTR)		/* as of this writing, always non-NULL, but better to check in error case  */	\
		close_gd_file(FPTR);										\
	RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(8) ERR_ZGBLDIRACC, 6, RTS_ERROR_MSTR(v), LEN_AND_LIT(" Damage to "),	\
		LEN_AND_LIT(TEXT));										\
} MBEND

/*
 Function:       ZGBLDIR

		This function searches the list of global directory names for
		the specified names.  If not found, it adds the new name to the
		list and calls GD_LOAD.  A pointer to the global directory
		structure is returned, and the name entry is pointed at it.
		The global directory pointer is then returned to the caller.

Syntax:         gd_addr *zgbldir(mval *v)

Prototype:      ?

Return:         *gd_addr -- a pointer to the global directory structure

Arguments:      mval *v	-- an mval that contains the name of the global
		directory to be accessed.

Side Effects:   NONE

Notes:          NONE
-*/
gd_addr *zgbldir(mval *v)
{
	gd_addr		*gd_ptr;
	gdr_name	*name;
	unmanaged_mstr		temp_mstr, *tran_name;

	for (name = gdr_name_head;  name;  name = (gdr_name *)name->link)
		if (v->str.len == name->name.len && !memcmp(v->str.addr, name->name.addr, v->str.len))
			return name->gd_ptr;
	if (!v->str.len)
	{
		temp_mstr.addr = GTM_GBLDIR;
		temp_mstr.len = sizeof(GTM_GBLDIR) - 1;
		tran_name = get_name(&temp_mstr);
	} else
		tran_name = get_name(&v->str.umstr);
	gd_ptr = gd_load(tran_name);
	name = (gdr_name *)malloc(sizeof(gdr_name));
	if ((name->name.len = v->str.len))	/* Note embedded assignment */
	{
		name->name.addr = (char *)malloc(v->str.len);
		memcpy(name->name.addr, v->str.addr, v->str.len);
	}
	/* Store translated global directory name as well */
	assert(tran_name->len);
	name->exp_name = *tran_name;
	/* free up memory allocated for mstr field in get_name.
	 * memory allocated for addr field of the mstr is needed as it has been copied over to "name->exp_name" */
	free(tran_name);

	if (gdr_name_head)
		name->link = (gdr_name *)gdr_name_head;
	else
		name->link = 0;
	gdr_name_head = name;
	gdr_name_head->gd_ptr = gd_ptr;
	return gd_ptr;
}

/*+
Function:       ZGBLDIR_NAME_LOOKUP_ONLY

		This function searches the list of global directory names for
		the specified names.  If not found, it retruns NULL.

Syntax:         gd_addr *zgbldir_name_lookup_only(mval *v)

Prototype:      ?

Return:         *gd_addr -- a pointer to the global directory structure

Arguments:      mval *v	-- an mval that contains the name of the global
		directory to be accessed.  The name may require translation.

Side Effects:   NONE

Notes:          NONE
-*/
gd_addr *zgbldir_name_lookup_only(mval *v)
{
	gd_addr		*gd_ptr;
	gdr_name	*name;
	mstr		temp_mstr, *tran_name;

	for (name = gdr_name_head;  name;  name = (gdr_name *)name->link)
		if (v->str.len == name->name.len && !memcmp(v->str.addr, name->name.addr, v->str.len))
			return name->gd_ptr;
	return NULL;
}

/*+
Function:       GD_LOAD

Syntax:		gd_addr *gd_load(mstr *gd_name)

		Open a global directory file and verify that it is a valid GD.
		Determine if it has already been opened.  If not, setup and
		initialize the GT.M structures used to access the GD based on
		the information in the file, enter in the linked list of global
		directories and return a pointer to it.  If already opened, return
		a pointer to it.

Prototype:      ?

Return:         gd_addr *	(all errors are signalled)

Arguments:	gd_name is the name of the file to be opened

Side Effects:   None
Notes:          A) While checking may be done earlier for duplicate names,
		unique identification of files can require OS specific
		operations useable only after the file is open, so checks
		must be done within this function for duplicate files.
-*/
gd_addr *gd_load(unmanaged_mstr *v)
{
	boolean_t		currMapIsSpanning, gdHasSpanGbls, *isSpannedReg, prevMapIsSpanning;
	gd_addr			*gd_addr_ptr, *table;
	gd_binding		*map, *map_top, *next_stats_map;
	gd_gblname		*gnam, *gnam_top;
	gd_region		*base_reg, *first_stats_reg, *reg, *reg_top, *stats_reg;;
	header_struct		disp_head, *header, temp_head;
	uint4			content_size, size, t_offset;
	int			arraysize, disp_len, i, n_gblnames, n_maps, n_regions, n_segments;
	trans_num		*array;
	uint4			reg_index;
	unsigned char		regname[MAX_MIDENT_LEN + 1];
	UINTPTR_T		regions_offset, segments_offset, offset_delta;
	void			*file_ptr; /* is a temporary structure as the file open and manipulations are currently stubs */
	DCL_THREADGBL_ACCESS;

	SETUP_THREADGBL_ACCESS;
	file_ptr = open_gd_file(v);
	for (gd_addr_ptr = gd_addr_head;  gd_addr_ptr;  gd_addr_ptr = gd_addr_ptr->link)
	{	/* if already open then return old structure */
		if (comp_gd_addr(gd_addr_ptr, file_ptr))
		{
			close_gd_file(file_ptr);
			return gd_addr_ptr;
		}
	}
	file_read(file_ptr, sizeof(header_struct), (uchar_ptr_t)&temp_head, 1);		/* Read in header and verify is valid GD */
	for (i = 0;  i < GDE_LABEL_NUM;  i++)
	{
		if (!memcmp(temp_head.label, gde_labels[i], GDE_LABEL_SIZE - 1))
			break;
	}
	if (GDE_LABEL_NUM == i)
	{
		close_gd_file(file_ptr);
		disp_len = sizeof(disp_head.label);
		format2disp(temp_head.label, sizeof(temp_head.label), disp_head.label, &disp_len);
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(8) ERR_GDINVALID, 6, v->len, v->addr, LEN_AND_LIT(GDE_LABEL_LITERAL),
			disp_len, disp_head.label);
	}
	size = LEGAL_IO_SIZE(temp_head.filesize);
	if (size < (sizeof(header_struct) + sizeof(gd_addr)))
	{	/* File too small to contain the gd_addr structure after header -  */
		close_gd_file(file_ptr);
		RTS_ERROR_CSA_ABT(NULL, VARLSTCNT(8) ERR_GDINVALID, 6, RTS_ERROR_MSTR(v), LEN_AND_LIT(GDE_LABEL_LITERAL),
			GDE_LABEL_SIZE - 1, temp_head.label);
	}
	header = (header_struct *)malloc(size);					/* malloc'd gd_addr lives after successful load */
	file_read(file_ptr, size, (uchar_ptr_t)header, 1);			/* Read in body of file */
	table = (gd_addr *)((char *)header + sizeof(header_struct));
	content_size = size - sizeof(header_struct);
	n_regions = table->n_regions;
	n_segments = table->n_segments;
	n_maps = table->n_maps;
	n_gblnames = table->n_gblnames;
	if (n_regions != n_segments)
		ZGBLDIR_FAIL(file_ptr, NULL, "region to segment match"); /* now 1:1 -  */
	if ((0 == n_regions) || (0 == n_maps))
		ZGBLDIR_FAIL(file_ptr, NULL, "region or map count");
	if (((UINTPTR_T)table->end > (UINTPTR_T)content_size)			
			|| GLD_SECT_OUT_BND(table->maps, n_maps, sizeof(gd_binding), content_size)
			|| GLD_SECT_OUT_BND(table->regions, n_regions, sizeof(gd_region), content_size)
			|| GLD_SECT_OUT_BND(table->segments, n_segments, sizeof(gd_segment), content_size)
			|| GLD_SECT_OUT_BND(table->gblnames, n_gblnames, sizeof(gd_gblname), content_size)
			|| ((0 != (UINTPTR_T)table->instinfo)
			&& GLD_SECT_OUT_BND(table->instinfo, 1, sizeof(gd_inst_info), content_size)))
		ZGBLDIR_FAIL(file_ptr, NULL, "bounds"); /* sections doen't add up -  */
	regions_offset = (UINTPTR_T)table->regions;
	segments_offset = (UINTPTR_T)table->segments;
	if ((0 != table->local_locks)				/* redundant paranoia  */
			&&((table->local_locks < table->regions) || ((UINTPTR_T)table->local_locks >= segments_offset)))
		ZGBLDIR_FAIL(file_ptr, NULL, "local locks mapping");
	if ((regions_offset - (UINTPTR_T)table->maps) - (sizeof(gd_binding) * n_maps) != table->var_maps_len)
		ZGBLDIR_FAIL(file_ptr, NULL, "map length");	/* redundant paranoia  */
	table->local_locks = (struct gd_region_struct *)((UINTPTR_T)table->local_locks + (UINTPTR_T)table);
	table->maps = (struct gd_binding_struct *)((UINTPTR_T)table->maps + (UINTPTR_T)table);
	table->regions = (struct gd_region_struct *)(regions_offset + (UINTPTR_T)table);
	table->segments = (struct gd_segment_struct *)(segments_offset + (UINTPTR_T)table);
	table->gblnames = (struct gd_gblname_struct *)((UINTPTR_T)table->gblnames + (UINTPTR_T)table);
	table->instinfo = (struct gd_inst_info_struct *)((UINTPTR_T)table->instinfo + (UINTPTR_T)table);
	if (table == (gd_addr *)table->instinfo)
		table->instinfo = NULL;
	table->end = (table->end + (UINTPTR_T)table);
	isSpannedReg = (boolean_t *)malloc(2 * n_regions * sizeof(boolean_t));	/* region potentially has a statdb partner */
	for (reg = table->regions, reg_top = reg + n_regions; reg < reg_top; reg++)
	{	/* [dynamic] segments are not necessarily ordered in alignment with their regions hence the dancing */
		/* `reg->dyn.offset` must fit inside `segments_offset` */
		if ((0 > (UINTPTR_T)reg->dyn.offset) || ((UINTPTR_T)reg->dyn.offset < segments_offset))
			ZGBLDIR_FAIL(file_ptr, NULL, "region offset");	
		offset_delta = (UINTPTR_T)reg->dyn.offset - segments_offset;
		if ((0 != (offset_delta % sizeof(gd_segment)))		/* Validate alignment and index inside segment array size */
				|| ((offset_delta / sizeof(gd_segment)) >= n_segments))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "region alignment"); 
		reg->dyn.addr = &table->segments[offset_delta / sizeof(gd_segment)];
		isSpannedReg[reg - table->regions] = FALSE;
		reg->owning_gd = table; /* backpointer from region to owning gbldir */
	}
	IF_LIBAIO(table->thread_gdi = NULL;)
	prevMapIsSpanning = FALSE;
	currMapIsSpanning = FALSE;
	gdHasSpanGbls = FALSE;
	t_offset = sizeof(gd_addr) + (sizeof(gd_binding) * n_maps);
	for (content_size = 0, map = table->maps, map_top = map + n_maps;  map < map_top; map++)
	{	/* regions are not necessarity ordered in alignment with their maps hence the dancing */
		/* `map->reg.offset` must fit inside `regions_offset` */
		if ((0 > (UINTPTR_T)map->reg.offset) || ((UINTPTR_T)map->reg.offset < regions_offset))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "map offset");	
		offset_delta = (UINTPTR_T)map->reg.offset - regions_offset;
		if ((0 != (offset_delta % sizeof(gd_region)))		/* Validate alignment and index inside region array size */
				|| ((offset_delta / sizeof(gd_region)) >= n_regions))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "map alignment");	
		if ((MAX_KEY_SZ < map->gvkey_len) || (MAX_NM_LEN < map->gvname_len) || (map->gvkey_len < map->gvname_len))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "key length");	
		map->reg.addr = (gd_region *)(map->reg.offset + (UINTPTR_T)table);
		currMapIsSpanning = ((map->gvname_len + 1) != map->gvkey_len);
		if (currMapIsSpanning)
			gdHasSpanGbls = TRUE;
		if (currMapIsSpanning || prevMapIsSpanning)
			isSpannedReg[map->reg.addr - table->regions] = TRUE;
		prevMapIsSpanning = currMapIsSpanning;
		if ((t_offset + content_size) !=  map->gvkey.offset) /* bad key offset  */
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "key offset");
		map->gvkey.addr = (char *)(map->gvkey.offset + (UINTPTR_T)table);
		if ((map->gvkey_len <= 1) || (0 != map->gvkey.addr[map->gvname_len]) || (0 != map->gvkey.addr[map->gvkey_len])
				|| (0 != map->gvkey.addr[map->gvkey_len - 1]) || ((map->gvname_len + 1) > map->gvkey_len))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "key");	/* bad key  */
		content_size += (map->gvkey_len + 1);				/* add 1 for terminator */
	}
	if (table->has_span_gbls != gdHasSpanGbls)
		ZGBLDIR_FAIL(file_ptr, isSpannedReg, "spanning designation");	
	for (reg = table->regions, reg_top = reg + n_regions; reg < reg_top; reg++)
	{
		if (reg->is_spanned != isSpannedReg[reg - table->regions])
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "spanning");	
		/* Validate "reg->statsDB_reg_index" */
		reg_index = reg->statsDB_reg_index;
		if ((INVALID_STATSDB_REG_INDEX == reg_index) || !(reg_index < n_regions))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB alignment");
		if (IS_STATSDB_REGNAME(reg))
		{	/* is a statsDB reg */
			stats_reg = reg;
			base_reg = &table->regions[reg_index];
		} else
		{	/* is a base reg */
			base_reg = reg;
			stats_reg = &table->regions[reg_index];
		}
		if (!IS_BASEDB_REGNAME(base_reg) || !IS_STATSDB_REGNAME(stats_reg))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB state");	
		if ((base_reg->statsDB_reg_index != (stats_reg - table->regions))
				|| (stats_reg->statsDB_reg_index != (base_reg - table->regions)))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB relation"); 
		if ((base_reg->rname_len != stats_reg->rname_len) || !(ARRAYSIZE(regname) > base_reg->rname_len))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB check");	
		upper_to_lower(regname, REG_STR_LEN(base_reg));
		if (memcmp(regname, (stats_reg)->rname, (stats_reg)->rname_len))	/* BYPASSOK */
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB naming");	
		/* Since a statsdb region points to an MM database, setting defer_time=0 in that segment
		 * automatically disables flush timers (wcs_stale) from being set up. GDE should have ensured this.
		 */
		if (0 != stats_reg->dyn.addr->defer_time)
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB MM");	
		/* The below is relied upon by "gvcst_init". If it fails, it most likely means sizeof("gvstats_rec_t")
		 * has increased enough to cause GDE to calculate the statsdb blk size as 1536 instead. Fix macro accordingly.
		 */
		if (STATSDB_BLK_SIZE != stats_reg->dyn.addr->blk_size)
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB block size"); 
		/* Similar checks for a few other critical fields that are initialized in GDE & GT.M ("gvcst_init") */
		if (!stats_reg->mumps_can_bypass || (STATSDB_MAX_KEY_SIZE != stats_reg->max_key_size)
				|| (STATSDB_MAX_REC_SIZE != stats_reg->max_rec_size))
			ZGBLDIR_FAIL(file_ptr, isSpannedReg, "statsDB key size"); 
	}
	free(isSpannedReg);
	for (gnam = table->gblnames, gnam_top = gnam + n_gblnames; gnam < gnam_top; gnam++)
	{
		if ((sizeof(gnam->gblname) != (MAX_MIDENT_LEN + 1)) || (0 != gnam->gblname[MAX_MIDENT_LEN]))
			ZGBLDIR_FAIL(file_ptr, NULL, "name");	/* bad name  */
	}
	table->tab_ptr = (hash_table_umname *)malloc(sizeof(hash_table_umname));
	init_hashtab_umname(table->tab_ptr, 0, HASHTAB_NO_COMPACT, HASHTAB_NO_SPARE_TABLE);
	/* For most MUPIP commands (except those that can do logical database updates ("is_replicator" == TRUE)
	 * or MUPIP RUNDOWN or MUPIP CREATE, hide the statsdb regions so the commands do not even know about them
	 * let alone operate on them. All of them would have set TREF(ok_to_see_statsdb_regs) appropriately.
	 */
	if (!TREF(ok_to_see_statsdb_regs))
	{
		first_stats_reg = NULL;
		/* Coalesce the regions first given that at least one stats region will always exist (GDE ensures this) */
		for (reg = table->regions, reg_top = reg + n_regions; reg < reg_top; reg++)
		{
			reg->reservedDBFlags |= RDBF_NOSTATS;
			/* Assert that csa has not been allocated yet so that reservedDBFlags can stay in sync */
			assert(!reg->dyn.addr->file_cntl || !reg->dyn.addr->file_cntl->file_info);
			if ((NULL == first_stats_reg) && IS_STATSDB_REGNAME(reg))
			{
				first_stats_reg = reg;
				break;
			}
		}
		if (NULL != first_stats_reg)
		{
			for (reg = first_stats_reg; reg < reg_top; reg++)
			{	/* Once a stats reg has been seen, all following regions should be stats regions. Check that */
				if (!IS_STATSDB_REGNAME(reg))
					ZGBLDIR_FAIL(file_ptr, NULL, "statsDB order"); 
			}
			n_regions = table->n_regions = first_stats_reg - table->regions;
			/* Coalesce the maps next. Move the non-statsdb-maps into one contiguous array */
			map = table->maps;
			map_top = map + n_maps;
			if ((!IS_BASEDB_REGNAME(map->reg.addr))			/* first map entry should be nonstats region */
					|| (!IS_BASEDB_REGNAME(map_top[-1].reg.addr)))	/* last map should be nonstats region */
				ZGBLDIR_FAIL(file_ptr, NULL, "statsdb location"); /*map */
			next_stats_map = NULL;
			for ( ;  map < map_top; map++)
			{
				reg = map->reg.addr;
				if (IS_BASEDB_REGNAME(reg))
				{
					if (NULL != next_stats_map)
						*next_stats_map++ = *map;
				} else if (NULL == next_stats_map)
					next_stats_map = map;
			}
			if ((NULL == next_stats_map) || (next_stats_map >= map_top))
				ZGBLDIR_FAIL(file_ptr, NULL, "statsdb layout"); /*map  */
			table->n_maps = next_stats_map - table->maps;
		}
	}
	if (table->has_span_gbls && (TREF(gd_targ_reg_array_size) < n_regions))
	{
		array = TREF(gd_targ_reg_array);
		if (NULL != array)
			free(array);
		arraysize = n_regions * sizeof(*array);
		array = malloc(arraysize);
		memset(array, 0, arraysize);
		TREF(gd_targ_reg_array) = array;
		TREF(gd_targ_reg_array_size) = n_regions;
	}
	if (table->ygs_map_entry_changed)
		ZGBLDIR_FAIL(file_ptr, NULL, "initialization"); /* bad initialization  */
	table->is_dummy_gbldir = FALSE;
	table->link = gd_addr_head;
	if (0 != fill_gd_addr_id(table, file_ptr))
		ZGBLDIR_FAIL(file_ptr, NULL, "gld file");
	gd_addr_head = table;
	close_gd_file(file_ptr);
	return table;
}

/*+
Function:       GET_NEXT_GDR

		This function returns the next entry in the list of open
		global directories.  If the input parameter is zero, the
		first entry is returned, otherwise the next entry in the
		list is returned.  If the input parameter is not a member
		of the list, then zero will be returned.

Syntax:         gd_addr *get_next_gdr(gd_addr *prev)

Prototype:      ?

Return:         *gd_addr -- a pointer to the global directory structure

Arguments:      The previous global directory accessed;

Side Effects:   NONE

Notes:          NONE
-*/
gd_addr *get_next_gdr(gd_addr *prev)
{
	gd_addr	*ptr;

	if (NULL == prev)
		return gd_addr_head;
	return prev->link;
}

/* Maintain list of regions for GTCM_SERVER */
void cm_add_gdr_ptr(gd_region *greg)
{
	gd_addr	*ga;

	ga = (gd_addr *)malloc(sizeof(gd_addr));
	ga->end = 0;	/* signifies a GT.CM gd_addr */
	ga->regions = greg;
	ga->n_regions = 1;
	ga->link = gd_addr_head;
	gd_addr_head = ga;
	return;
}

void cm_del_gdr_ptr(gd_region *greg)
{
	gd_addr	*ga1, *ga2;

	for (ga1 = ga2 = gd_addr_head;  ga1;  ga1 = ga1->link)
	{
		if (ga1->regions == greg)
		{
			if (ga1 == gd_addr_head)
				gd_addr_head = ga1->link;
			else
				ga2->link = ga1->link;
			free(ga1);
			break;
		}
		ga2 = ga1;
	}
	return;
}

boolean_t get_first_gdr_name(gd_addr *current_gd_header, unmanaged_mstr *log_nam)
{
	gdr_name	*name;

	for (name = gdr_name_head;  name;  name = (gdr_name *)name->link)
	{
		if (name->gd_ptr == current_gd_header)
		{
			*log_nam = name->exp_name;
			return (TRUE);
		}
	}
	return FALSE;
}

void gd_rundown(void)		/* Wipe out the global directory structures */
{
	gd_addr		*gda_cur, *gda_next;
	gdr_name	*gdn_cur, *gdn_next;

	for (gda_cur = gd_addr_head;  NULL != gda_cur; gda_cur = gda_next)
	{
		gda_next = gda_cur->link;
		if (gda_cur->end)
		{
			gd_ht_kill(gda_cur->tab_ptr, TRUE);
			free(gda_cur->tab_ptr);		/* free up hashtable malloced in gd_load() */
			free(gda_cur->id);		/* free up gd_id malloced in gd_load()/fill_gd_addr_id() */
			free((char *)gda_cur - sizeof(header_struct));	/* free up global directory itself */
		} else
			free(gda_cur);	/* GT.CM gd_addr and hence header_struct wasn't malloced in cm_add_gdr_ptr */
	}
	assert(NULL == gv_target_list);
	gd_header = gd_addr_head = (gd_addr *)NULL;
	for (gdn_cur = gdr_name_head; NULL != gdn_cur; gdn_cur = gdn_next)
	{
		gdn_next = (gdr_name *)gdn_cur->link;
		if (gdn_cur->name.len)
			free(gdn_cur->name.addr);
		free(gdn_cur);
	}
	gdr_name_head = (gdr_name *)NULL;
}

void gd_ht_kill(hash_table_umname *table, boolean_t contents)	/* wipe out the hash table corresponding to a gld */
{
	ht_ent_umname	*tabent, *topent;
	gvnh_reg_t	*gvnh_reg;
	gv_namehead	*gvt;
	gvnh_spanreg_t	*gvspan;
	int		i;

	if (contents)
	{
		for (tabent = table->base, topent = tabent + table->size; tabent < topent; tabent++)
		{
			if (HTENT_VALID_UMNAME(tabent, gvnh_reg_t, gvnh_reg))
			{
				gvspan = gvnh_reg->gvspan;
				if (NULL == gvspan)
				{
					gvt = gvnh_reg->gvt;
					DEBUG_ONLY(gvnh_reg->gvt = NULL;)	/* or else targ_free() might assert fail */
					TARG_FREE_IF_NEEDED(gvt);
				} else
				{	/* this global spans more than one region. free up gvts corresponding to those regions */
					for (i = 0; i < (gvspan->max_reg_index - gvspan->min_reg_index + 1); i++)
					{
						gvt = GET_REAL_GVT(gvspan->gvt_array[i]);
						if (NULL != gvt)
						{
#							ifdef DEBUG
							/* below is needed to ensure "targ_free" does not assert fail */
							gvspan->gvt_array[i] = NULL;
							if (gvt == gvnh_reg->gvt)
								gvnh_reg->gvt = NULL;
#							endif
							TARG_FREE_IF_NEEDED(gvt);
						}
					}
					free(gvspan);
				}
				free(gvnh_reg);
			}
		}
	}
	free_hashtab_umname(table);
	/* We don't do a free(table) in this generic routine because it is called both by GT.M and GT.CM
	 * and GT.CM retains the table for reuse while GT.M doesn't. GT.M fgncal_rundown() takes care of
	 * this by freeing it up explicitly (after a call to ht_kill) in gd_rundown() [dpgbldir.c]
	 */
	return;
}
