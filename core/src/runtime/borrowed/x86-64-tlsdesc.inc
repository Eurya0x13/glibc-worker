	/* The caller adds its real FS base to the returned offset. */
	pushq	%rcx
	cfi_adjust_cfa_offset(8)
	movq	%fs:0, %rcx
	cmpq	__gw_trial_local_slots(%rip), %rcx
	je	.Lgw_static_slot0
	cmpq	__gw_trial_local_slots+16(%rip), %rcx
	jne	.Lgw_static_done
	addq	__gw_trial_local_slots+24(%rip), %rax
	jmp	.Lgw_static_adjust
.Lgw_static_slot0:
	addq	__gw_trial_local_slots+8(%rip), %rax
.Lgw_static_adjust:
	subq	%rcx, %rax
.Lgw_static_done:
	popq	%rcx
	cfi_adjust_cfa_offset(-8)
