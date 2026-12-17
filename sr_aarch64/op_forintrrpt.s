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

/* op_forintrrpt.s */

	.include "g_msf.si"
	.include "linkage.si"
#	include "debug.si"

	.data
	.extern	neterr_pending

	.text
	.extern	gvcmz_neterr
	.extern	async_action
	.extern	outofband_clear
	.extern	op_forloop


/*
 * Takes the place of op_forloop in the transfer table while an outofband event is pending, so has the same arguments.
 */
ENTRY op_forintrrpt
	stp	x29, x30, [sp, #-48]!
	mov	x29, sp
	CHKSTKALIGN				/* Verify stack alignment */
	stp	x0, x1, [x29, #16]		/* Save the op_forloop arguments */
	str	x2, [x29, #32]
	adrp	x2, neterr_pending
	add	x2, x2, :lo12:neterr_pending
	ldrb	w9, [x2]
	cbz	w9, l1
	bl	outofband_clear
	mov	x0, xzr
	bl	gvcmz_neterr
l1:
	mov	w0, wzr
	bl	async_action			/* Returns if the event cannot be handled yet (e.g. MUPIP STOP while holding crit) */
	ldp	x0, x1, [x29, #16]		/* Restore the op_forloop arguments */
	ldr	x2, [x29, #32]
	mov	sp, x29
	ldp	x29, x30, [sp], #48
	b	op_forloop			/* Do the iteration that this call is for. op_forloop returns to our caller. */
