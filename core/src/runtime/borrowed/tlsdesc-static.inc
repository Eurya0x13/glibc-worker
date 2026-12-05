#if IS_IN (rtld)
#include <gw-carrier-slots.h>
	/* Descriptor calls must preserve integer registers other than x0, all
	   vector registers, and the carrier x18. No call into libc from ld.so. */
	stp	x1, x2, [sp, #-32]!
	cfi_adjust_cfa_offset (32)
	stp	x3, x4, [sp, #16]
	mrs	x1, tpidr_el0
	adrp	x2, .Ltrial_slots
	add	x2, x2, :lo12:.Ltrial_slots
	ldar	x3, [x2]
	eor	x3, x3, x1
.rept GW_TRIAL_CARRIER_SLOTS - 1
	cbz	x3, .Ltrial_found
	add	x2, x2, #16
	ldar	x3, [x2]
	eor	x3, x3, x1
.endr
	cbnz	x3, .Ltrial_done
.Ltrial_found:
	ldr	x4, [x2, #8]
	sub	x4, x4, x1
	add	x0, x0, x4
.Ltrial_done:
	ldp	x3, x4, [sp, #16]
	ldp	x1, x2, [sp], #32
	cfi_adjust_cfa_offset ( -32 )
	.pushsection .bss
	.p2align 4
	.global __gw_trial_slots
	.type __gw_trial_slots, %object
__gw_trial_slots:
.Ltrial_slots:
	.zero 16 * GW_TRIAL_CARRIER_SLOTS
	.size __gw_trial_slots, .-__gw_trial_slots
	.popsection
#endif
