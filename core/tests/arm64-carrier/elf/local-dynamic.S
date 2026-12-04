/* An explicit module-base LD access. GCC 14 emits GD for this C fixture
 * even with -ftls-model=local-dynamic, so keep the two cases separate. */
.text
.global address
.type address,%function
address:
	stp	x29, x30, [sp, #-16]!
	adrp	x0, :tlsldm:cell
	add	x0, x0, #:tlsldm_lo12_nc:cell
	bl	__tls_get_addr
	add	x0, x0, #:dtprel_hi12:cell
	add	x0, x0, #:dtprel_lo12_nc:cell
	ldp	x29, x30, [sp], #16
	ret
.size address, .-address

.section .tdata,"awT",%progbits
.p2align 2
cell:	.word 5
.section .note.GNU-stack,"",%progbits
