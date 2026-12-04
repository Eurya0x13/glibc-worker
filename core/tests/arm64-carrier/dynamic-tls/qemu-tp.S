/* Only the single-threaded QEMU control uses fake carrier TPs. The Android
 * fixture preserves the real hardware TP on actual Java-created carriers. */
.text
.global with_test_tp
.type with_test_tp,%function
with_test_tp:
  stp x19, x30, [sp, #-16]!
  mrs x19, tpidr_el0
  msr tpidr_el0, x0
  mov x0, x2
  blr x1
  msr tpidr_el0, x19
  ldp x19, x30, [sp], #16
  ret
.size with_test_tp, .-with_test_tp
.section .note.GNU-stack,"",%progbits
