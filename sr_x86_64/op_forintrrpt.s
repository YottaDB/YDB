#################################################################
#								#
# Copyright (c) 2007-2015 Fidelity National Information 	#
# Services, Inc. and/or its subsidiaries. All rights reserved.	#
#								#
# Copyright (c) 2017-2026 YottaDB LLC and/or its subsidiaries.	#
# All rights reserved.						#
#								#
#	This source code contains the intellectual property	#
#	of its copyright holder(s), and is made available	#
#	under a license.  If you do not know the terms of	#
#	the license, please stop and do not read further.	#
#								#
#################################################################

	.include "g_msf.si"
	.include "linkage.si"
#	include "debug.si"

	.data
	.extern	neterr_pending
	.extern	restart_pc

	.text
	.extern	gvcmz_neterr
	.extern	async_action
	.extern	outofband_clear
	.extern	op_forloop

#
# Takes the place of op_forloop in the transfer table while an outofband event is pending, so has the same arguments.
#
ENTRY	op_forintrrpt
	pushq	%rdi				# Save the op_forloop arguments. This also aligns the stack to 16 bytes.
	pushq	%rsi
	pushq	%rdx
	CHKSTKALIGN				# Verify stack alignment
	cmpb	$0, neterr_pending(%rip)
	je	l1
	call	outofband_clear
	movq	$0, %rdi
	call	gvcmz_neterr
l1:
	movl	$0, %edi
	call	async_action			# Returns if the event cannot be handled yet (e.g. MUPIP STOP while holding crit)
	popq	%rdx				# Restore the op_forloop arguments
	popq	%rsi
	popq	%rdi
	jmp	op_forloop			# Do the iteration that this call is for. op_forloop returns to our caller.
# Below line is needed to avoid the ELF executable from ending up with an executable stack marking.
# This marking is not an issue in Linux but is in Windows Subsystem on Linux (WSL) which does not enable executable stack.
.section        .note.GNU-stack,"",@progbits
