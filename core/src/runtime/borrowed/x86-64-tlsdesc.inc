	/* The caller adds its real FS base to the returned offset. */
	pushq	%rcx
	cfi_adjust_cfa_offset(8)
	movq	%fs:0, %rcx
	.set .Lgw_static_offset, 0
.rept GW_TRIAL_CARRIER_SLOTS
	cmpq	__gw_trial_local_slots+.Lgw_static_offset(%rip), %rcx
	jne	1f
	addq	__gw_trial_local_slots+.Lgw_static_offset+8(%rip), %rax
	subq	%rcx, %rax
	jmp	.Lgw_static_done
1:
	.set .Lgw_static_offset, .Lgw_static_offset+16
.endr
.Lgw_static_done:
	popq	%rcx
	cfi_adjust_cfa_offset(-8)
