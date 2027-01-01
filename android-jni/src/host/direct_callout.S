/* Direct same-carrier reverse-JNI trampoline for borrowed carriers.
 * Lives in Host libglibc_bridge.so so Guest libraries never touch ARM64 x18.
 * Preserves all argument registers (x1..x4 / rsi..r8 and v0..v7 / xmm0..xmm7)
 * and restores Host sp (and x18 on ARM64) before calling the typed Host helper.
 *
 * Signature:
 *   gw_host_callout(ctx, a1, a2, a3, a4, host_fn)
 *
 * Offsets into struct jni_domain_context (verified in direct_callout.h):
 *   0   : exchange.host.sp
 *   120 : exchange.host.saved[12] (ARM64 Host x18)
 *   192 : exchange.host.saved[21..22] (ARM64 FPCR/FPSR)
 *   208 : exchange.host.saved[23..24] (VM JNIEnv and live table)
 *   248 : exchange.host.saved[28] (struct host_context *)
 *   256 : exchange.guest.sp
 */
.text
.global gw_host_callout
.hidden gw_host_callout
.type gw_host_callout, %function

#if defined(__aarch64__)
/* A VM-handle leaf has the original JNI ABI. Load the current slot (x5
 * byte offset) on every invocation, retaining CheckJNI / JVMTI changes.
 * x6 holds the first argument across the shared stack switch. */
.global gw_host_vm_callout
.hidden gw_host_vm_callout
.type gw_host_vm_callout, %function
gw_host_vm_callout:
    .cfi_startproc
    hint #34
    /* Launch the pair load independently of both control reads and
     * fetch Host sp before the acquire of the live function slot. */
    ldp x6, x7, [x0, #208]
    mrs x15, fpsr
    mrs x14, fpcr
    add x5, x7, x5
    ldr x10, [x0, #0]
    ldr x11, [x0, #256]
    ldar x5, [x5]
    b .Lhave_host_sp
    .cfi_endproc
.size gw_host_vm_callout, .-gw_host_vm_callout

gw_host_callout:
    .cfi_startproc
    hint #34
    ldp x6, x11, [x0, #248]         /* Host context and suspended Guest sp */
    /* Start both reads before the independent stack and frame work. */
    mrs x15, fpsr
    mrs x14, fpcr
    ldr x10, [x0, #0]
.Lhave_host_sp:
    mov x9, sp
    str x9, [x0, #256]

    ldp x16, x17, [x0, #192]

    /* Restore Host x18 BEFORE moving sp onto the Host stack so any
     * asynchronous signal arriving after mov sp sees a live Host x18. */
    mov x12, x18
    ldr x18, [x0, #120]
    /* Host sp is an aligned AAPCS64 frame, including on reentry. */
    sub x13, x10, #64
    mov sp, x13

    /* x19 carries the context across the Host call. The Host ABI keeps
     * x29 intact. The frame stays private to this invocation on reentry. */
    stp x19, x30, [sp, #0]
    stp x9, x10, [sp, #16]
    stp x11, x12, [sp, #32]
    mov x19, x0
    str x13, [x0, #0]

    /* A callback may enter another Guest method, overwriting the shared
     * Host save area. Keep independent FPCR/FPSR snapshots as 32-bit
     * fields, like AArch64 fpsimd_context. The domain slots remain 64-bit. */
    stp w14, w15, [sp, #48]
    stp w16, w17, [sp, #56]
    cmp x14, x16
    b.eq 1f
    msr fpcr, x16
1:  cmp x15, x17
    b.eq 2f
    msr fpsr, x17
2:
    mov x0, x6
    blr x5

    /* Read Host FPCR while reloading. Restore Guest status unconditionally. */
    mrs x17, fpcr
    ldp w15, w16, [sp, #56]
    stp x15, x16, [x19, #192]
    ldp w15, w16, [sp, #48]
    ldp x11, x12, [sp, #32]
    ldp x9, x10, [sp, #16]
    cmp x15, x17
    b.eq 3f
    msr fpcr, x15
3:
    msr fpsr, x16
    str x10, [x19, #0]
    str x11, [x19, #256]
    ldp x19, x30, [sp, #0]

    /* Move sp back onto the Guest stack BEFORE restoring Guest x18. */
    mov sp, x9
    mov x18, x12
    ret
    .cfi_endproc
#elif defined(__x86_64__)
gw_host_callout:
    .cfi_startproc
    mov %rsp, %r10
    mov 0(%rdi), %r11
    mov 256(%rdi), %rax
    mov %r10, 256(%rdi)

    mov %r11, %rsp
    and $-16, %rsp
    sub $48, %rsp
    mov %r10, 0(%rsp)
    mov %r11, 8(%rsp)
    mov %rax, 16(%rsp)
    mov %rdi, 24(%rsp)
    mov %rsp, 0(%rdi)

    mov 248(%rdi), %rdi
    call *%r9

    mov 24(%rsp), %rdi
    mov 16(%rsp), %r11
    mov %r11, 256(%rdi)
    mov 8(%rsp), %r11
    mov %r11, 0(%rdi)
    mov 0(%rsp), %rsp
    ret
    .cfi_endproc
#else
#error Unsupported direct callout architecture
#endif

.size gw_host_callout, .-gw_host_callout
.section .note.GNU-stack,"",%progbits
