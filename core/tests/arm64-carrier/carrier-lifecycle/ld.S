.text
.global via_ld
.type via_ld,%function
/* Module-local reference to a hidden alias for the shared TLS definition. */
via_ld:
  stp x29, x30, [sp, #-16]!
  adrp x0, :tlsldm:local_bank
  add x0, x0, #:tlsldm_lo12_nc:local_bank
  bl __tls_get_addr
  add x0, x0, #:dtprel_hi12:local_bank
  add x0, x0, #:dtprel_lo12_nc:local_bank
  add x0, x0, #128
  ldp x29, x30, [sp], #16
  ret
.size via_ld, .-via_ld
.section .note.GNU-stack,"",%progbits
