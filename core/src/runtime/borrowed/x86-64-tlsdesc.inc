	/* The caller adds its real FS base to the returned offset. */
	pushq	%rcx
	cfi_adjust_cfa_offset(8)
	pushq	%rdx
	cfi_adjust_cfa_offset(8)
	movq	%fs:0, %rcx
	GW_TRIAL_FIND %rcx, %rdx, .Lgw_static_match, .Lgw_static_done
.Lgw_static_match:
	addq	8(%rdx), %rax
	subq	%rcx, %rax
.Lgw_static_done:
	popq	%rdx
	cfi_adjust_cfa_offset(-8)
	popq	%rcx
	cfi_adjust_cfa_offset(-8)
