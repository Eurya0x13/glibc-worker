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
 *   248 : exchange.host.saved[28] (struct host_context *)
 *   256 : exchange.guest.sp
 */
.text
.global gw_host_callout
.hidden gw_host_callout
.type gw_host_callout, %function

#if defined(__aarch64__)
gw_host_callout:
    .cfi_startproc
    /* Start both reads before the independent stack and frame work. */
    mrs x15, fpsr
    mrs x14, fpcr
    mov x9, sp
    ldr x10, [x0, #0]
    ldr x11, [x0, #256]
    str x9, [x0, #256]

    ldp x16, x17, [x0, #192]

    /* Restore Host x18 BEFORE moving sp onto the Host stack so any
     * asynchronous signal arriving after mov sp sees a live Host x18. */
    mov x12, x18
    ldr x18, [x0, #120]
    sub x13, x10, #96
    and x13, x13, #-16
    mov sp, x13

    stp x29, x30, [sp, #0]
    stp x9, x10, [sp, #16]
    stp x11, x12, [sp, #32]
    str x0, [sp, #48]
    str x13, [x0, #0]

    /* A callback may enter another Guest method, overwriting the shared
     * Host save area. Keep both sides' controls in this invocation's frame. */
    stp x14, x15, [sp, #64]
    stp x16, x17, [sp, #80]
    cmp x14, x16
    b.eq 1f
    msr fpcr, x16
1:  cmp x15, x17
    b.eq 2f
    msr fpsr, x17
2:
    ldr x0, [x0, #248]
    blr x5

    /* Overlap the Host reads with reloading this callback's frame. */
    mrs x13, fpsr
    mrs x17, fpcr
    ldr x14, [sp, #48]
    ldp x15, x16, [sp, #80]
    stp x15, x16, [x14, #192]
    ldp x15, x16, [sp, #64]
    ldp x11, x12, [sp, #32]
    ldp x9, x10, [sp, #16]
    ldp x29, x30, [sp, #0]
    cmp x15, x17
    b.eq 3f
    msr fpcr, x15
3:
    cmp x16, x13
    b.eq 4f
    msr fpsr, x16
4:
    str x10, [x14, #0]
    str x11, [x14, #256]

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
