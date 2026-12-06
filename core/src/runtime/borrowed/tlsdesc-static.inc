#if IS_IN (rtld)
#include <gw-carrier-slots.h>
	/* Descriptor calls must preserve integer registers other than x0, all
	   vector registers, and the carrier x18. No call into libc from ld.so. */
	stp	x1, x2, [sp, #-32]!
	cfi_adjust_cfa_offset (32)
	stp	x3, x4, [sp, #16]
	mrs	x1, tpidr_el0
	GW_TRIAL_FIND x1, x2, x3, .Ltrial_found, .Ltrial_done
.Ltrial_found:
	ldr	x4, [x2, #8]
	sub	x4, x4, x1
	add	x0, x0, x4
.Ltrial_done:
	ldp	x3, x4, [sp, #16]
	ldp	x1, x2, [sp], #32
	cfi_adjust_cfa_offset ( -32 )
	.pushsection .bss
	.p2align 3
	.global __gw_trial_blocks
	.type __gw_trial_blocks, %object
	.global __gw_trial_local_blocks
	.hidden __gw_trial_local_blocks
__gw_trial_blocks:
__gw_trial_local_blocks:
	.zero 8
	.size __gw_trial_blocks, .-__gw_trial_blocks
	.popsection
#endif
