#################################################################
#								#
# Copyright (c) 2018-2026 YottaDB LLC and/or its subsidiaries.	#
# All rights reserved.						#
#								#
# Copyright (c) 2018 Stephen L Johnson. All rights reserved.	#
#								#
#	This source code contains the intellectual property	#
#	of its copyright holder(s), and is made available	#
#	under a license.  If you do not know the terms of	#
#	the license, please stop and do not read further.	#
#								#
#################################################################

/* mum_tstart.s */
/* (re)start a GT.M stack frame
 *
 *	mum_tstart calls trans_code if proc_act_type is non-zero.  Then
 *	mum_tstart (re)loads the GT.M registers (including the code address)
 *	from the GT.M MUMPS stack frame and then jumps to the code address indicated
 *	by the GT.M MUMPS stack frame.
 */

	.include "linkage.si"
	.include "g_msf.si"
#	include "debug.si"

	.data
	.extern	frame_pointer
	.extern	proc_act_type
	.extern xfer_table

	.text
	.extern	trans_code

ENTRY mum_tstart
	CHKSTKALIGN				/* Verify stack alignment */
	adrp	x9, proc_act_type
	add	x9, x9, :lo12:proc_act_type
	ldrh	w10, [x9]
	cbz	x10, l1
	bl	trans_code
l1:
	getframe
	adrp	x23, xfer_table
	add	x23, x23, :lo12:xfer_table
	adrp	x19, frame_pointer
	add	x19, x19, :lo12:frame_pointer
	/* The bl of dm_start that entered this routine stays on the return stack for the return from this frame, so branch
	 * to the frame's code instead of using a ret (see SFF_RSB_ENTRY in stack_frame.h).
	 */
	mark_rsb_entry
	br	x30
