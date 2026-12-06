	/* The descriptor fast path needs both bases: logical for DTV,
	   physical (x4) to convert the absolute TLS address to a TP offset.
	   x1 holds the GNU dynamic descriptor argument for the slow path. */
	GW_TRIAL_FIND x4, x2, x3, .Ltrial_dynamic, .Ltrial_physical
.Ltrial_physical:
	ldr	x0, [x4, TCBHEAD_DTV]
	b	.Ltrial_dtventry
.Ltrial_dynamic:
	ldr	x0, [x2, #8]
	ldr	x0, [x0, TCBHEAD_DTV]
	cbz	x0, 2f
	ldur	x2, [x0, GW_DTV_CAPACITY]
	ldr	x3, [x1, TLSDESC_MODID]
	cmp	x3, x2
	b.hi	2f
	adrp	x2, _rtld_local
	add	x2, x2, :lo12:_rtld_local
	mov	x3, GW_TLS_GENERATION
	add	x2, x2, x3
	ldar	x2, [x2]
	ldr	x3, [x0, DTV_COUNTER]
	cmp	x2, x3
	b.ne	2f
.Ltrial_dtventry:
