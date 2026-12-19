/* Direct JNI forward call-in for Android ARM64 borrowed
 * carriers. Eliminates Host libffi closure marshalling, 2880-byte fb_call
 * framing, and coroutine domain_swap. VM handles allow stacked arguments.
 * In all three entries x29 holds the fixed Host frame base across calls.
 * Publish it for callbacks, then restore sp from the callee-saved register
 * after restoring x18. Overlap FP reads with frame loads and integer argument setup. */
#include "direct_handoff.h"
#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF
.text

/* Saved registers, integer arguments, optional FP arguments, then state.
 * Keep both sizes in the signed scaled range of the post-indexed LDP. */
.equ INT_FRAME, 96 + GW_SDK_STATE_BYTES
.equ FULL_FRAME, 160 + GW_SDK_STATE_BYTES
.if FULL_FRAME > 496 || (GW_SDK_STATE_BYTES & 15)
.error "Invalid call-in frame size"
.endif

.macro enter_frame bytes
    stp x29, x30, [sp, #-\bytes]!
    .cfi_def_cfa_offset \bytes
    .cfi_offset x29, -\bytes
    .cfi_offset x30, 8-\bytes
    stp x19, x20, [sp, #16]
    .cfi_offset x19, 16-\bytes
    .cfi_offset x20, 24-\bytes
    mov x29, sp
    .cfi_def_cfa_register x29
.endm

.macro leave_frame bytes
    ldp x19, x20, [sp, #16]
    .cfi_restore x19
    .cfi_restore x20
    ldp x29, x30, [sp], #\bytes
    .cfi_def_cfa sp, 0
    .cfi_restore x29
    .cfi_restore x30
    ret
.endm

.balign 16
.global gw_arm64_fast_stubs
.hidden gw_arm64_fast_stubs
.type gw_arm64_fast_stubs, %function
gw_arm64_fast_stubs:
.equ fast_stub_idx, 0
.rept 2048
    hint #34
    mov w17, #fast_stub_idx
    b gw_arm64_fast_callin_idx
    nop
.equ fast_stub_idx, fast_stub_idx + 1
.endr
.size gw_arm64_fast_stubs, .-gw_arm64_fast_stubs

.balign 16
.global gw_arm64_fast_callin
.hidden gw_arm64_fast_callin
.type gw_arm64_fast_callin, %function
gw_arm64_fast_callin_idx:
    mov x15, xzr
    adrp x16, gw_arm64_fast_bindings
    add x16, x16, :lo12:gw_arm64_fast_bindings
    ldr x17, [x16, w17, uxtw #3]
    tbnz x17, #0, .Lfast_full_entry

/* Integer and reference registers only. No d0..d7 or stack arguments. */
gw_arm64_fast_callin_int:
    .cfi_startproc
    enter_frame INT_FRAME
    mov x19, x17

    str x1, [sp, #40]               /* x0 (Host env) is passed separately */
    stp x2, x3, [sp, #48]
    stp x4, x5, [sp, #64]
    stp x6, x7, [sp, #80]

    /* Keep env in x0. Saved arguments stay private to this frame. */
    mov x1, x19
    add x2, sp, #96
    mov x3, x15
    bl gw_fast_callin_enter
    cbz x0, .Lfast_int_abort

    mrs x11, fpsr
    mrs x10, fpcr
    mov x16, x0
    ldr x20, [sp, #112]             /* state.domain_ctx */

    str x29, [x20, #0]               /* ctx->exchange.host.sp */
    str x18, [x20, #120]            /* ctx->exchange.host.saved[12] */
    stp x10, x11, [x20, #192]       /* ctx->exchange.host.saved[21..22] */

    ldp x0, x9, [sp, #96]           /* state.guest_env, state.guest_sp */
    ldr x1, [sp, #40]
    ldp x2, x3, [sp, #48]
    ldp x4, x5, [sp, #64]
    ldp x6, x7, [sp, #80]

    mov sp, x9
    blr x16

    mrs x13, fpsr
    mrs x12, fpcr
    mov x2, x19                     /* raw result stays in x0 */
    /* Restore Host x18 BEFORE moving sp back onto the Host stack. */
    ldr x18, [x20, #120]
    ldp x10, x11, [x20, #192]
    cmp x10, x12
    b.eq .Lfast_int_skip_fpcr
    msr fpcr, x10
.Lfast_int_skip_fpcr:
    cmp x11, x13
    b.eq .Lfast_int_skip_fpsr
    msr fpsr, x11
.Lfast_int_skip_fpsr:
    mov sp, x29

    add x1, sp, #96
    bl gw_fast_callin_leave

    .cfi_remember_state
    leave_frame INT_FRAME

.Lfast_int_abort:
    .cfi_restore_state
    mov x0, xzr
    leave_frame INT_FRAME
    .cfi_endproc

/* A compiled BambooJDK wrapper already knows the slot address. Like the
 * indexed path, read its live tagged value on every call. No additional
 * frame: return directly to the wrapper's native_return and OopMap. */
.balign 16
.global gw_arm64_guest_slot_dispatch
.hidden gw_arm64_guest_slot_dispatch
.type gw_arm64_guest_slot_dispatch, %function
gw_arm64_guest_slot_dispatch:
    hint #34
    mov x15, xzr
    b .Ldispatch_slot
.size gw_arm64_guest_slot_dispatch, .-gw_arm64_guest_slot_dispatch

/* TLS-aware wrappers supply a JavaThread-owned cache slot in x15. */
.balign 16
.global gw_arm64_guest_tls_dispatch
.hidden gw_arm64_guest_tls_dispatch
.type gw_arm64_guest_tls_dispatch, %function
gw_arm64_guest_tls_dispatch:
    hint #34
.Ldispatch_slot:
    ldr x17, [x17]
    tbz x17, #0, gw_arm64_fast_callin_int
.size gw_arm64_guest_tls_dispatch, .-gw_arm64_guest_tls_dispatch
.Lfast_full_entry:
gw_arm64_fast_callin:
    .cfi_startproc
    enter_frame FULL_FRAME
    bic x19, x17, #3               /* Untag the full-entry binding. */

    /* Save incoming JNI argument registers (x1..x7, d0..d7). */
    str x1, [sp, #40]               /* x0 (Host env) is passed separately */
    stp x2, x3, [sp, #48]
    stp x4, x5, [sp, #64]
    stp x6, x7, [sp, #80]
    stp d0, d1, [sp, #96]
    stp d2, d3, [sp, #112]
    stp d4, d5, [sp, #128]
    stp d6, d7, [sp, #144]

    /* Keep env in x0. Saved arguments stay private to this frame. */
    mov x1, x19
    add x2, sp, #160
    mov x3, x15
    tbnz x17, #1, .Lfast_stack_args
    bl gw_fast_callin_enter
.Lfast_entered:
    cbz x0, .Lfast_abort

    mrs x11, fpsr
    mrs x10, fpcr
    mov x16, x0
    ldr x20, [sp, #176]             /* state.domain_ctx */

    /* Publish Host stack, x18 and FP control for signals and callouts. */
    str x29, [x20, #0]               /* ctx->exchange.host.sp */
    str x18, [x20, #120]            /* ctx->exchange.host.saved[12] */
    stp x10, x11, [x20, #192]       /* ctx->exchange.host.saved[21..22] */

    /* Load Guest JNIEnv* into x0 and encoded/passthrough args into x1..x7, d0..d7. */
    ldp x0, x9, [sp, #160]          /* state.guest_env, state.guest_sp */
    ldr x1, [sp, #40]
    ldp x2, x3, [sp, #48]
    ldp x4, x5, [sp, #64]
    ldp x6, x7, [sp, #80]
    ldp d0, d1, [sp, #96]
    ldp d2, d3, [sp, #112]
    ldp d4, d5, [sp, #128]
    ldp d6, d7, [sp, #144]

    mov sp, x9
    blr x16

    mrs x13, fpsr
    mrs x12, fpcr
    mov x2, x19                     /* raw result stays in x0 */
    /* Restore Host x18 BEFORE moving sp back onto the Host stack. */
    ldr x18, [x20, #120]
    ldp x10, x11, [x20, #192]
    cmp x10, x12
    b.eq .Lfast_skip_fpcr
    msr fpcr, x10
.Lfast_skip_fpcr:
    cmp x11, x13
    b.eq .Lfast_skip_fpsr
    msr fpsr, x11
.Lfast_skip_fpsr:
    mov sp, x29

    /* Preserve integer/pointer return (x0) and FP return (d0) across leave. */
    str d0, [sp, #96]
    add x1, sp, #160
    bl gw_fast_callin_leave

    ldr d0, [sp, #96]
    .cfi_remember_state
    leave_frame FULL_FRAME

/* Only entries with stacked arguments need the original Host SP.
 * The low tag bit already selected this frame before the SP changed. */
.Lfast_stack_args:
    .cfi_restore_state
    add x4, sp, #FULL_FRAME
    bl gw_fast_stack_enter
    b .Lfast_entered

.Lfast_abort:
    mov x0, xzr
    fmov d0, xzr
    leave_frame FULL_FRAME
    .cfi_endproc
.size gw_arm64_fast_callin, .-gw_arm64_fast_callin

/* Direct stack-switch command invocation for borrowed carriers (libffi
 * native calls, FB_LOAD, FB_UNLOAD, FB_LOOKUP). Avoids coroutine PC conflicts
 * when mixed with gw_arm64_fast_callin and gw_guest_callout.
 *
 * void gw_arm64_callin_command(ctx, guest_execute_direct, call) */
.global gw_arm64_callin_command
.hidden gw_arm64_callin_command
.type gw_arm64_callin_command, %function
gw_arm64_callin_command:
    .cfi_startproc
    enter_frame 48
    mov x19, x0                     /* ctx */

    ldr x9, [x19, #0]               /* prev_host_sp */
    ldr x10, [x19, #256]            /* prev_guest_sp */
    stp x9, x10, [sp, #32]

    str x29, [x19, #0]              /* ctx->exchange.host.sp */
    str x18, [x19, #120]            /* ctx->exchange.host.saved[12] */
    mrs x12, fpcr
    mrs x13, fpsr
    stp x12, x13, [x19, #192]

    sub x10, x10, #16
    and x10, x10, #-16
    mov x0, x2
    mov sp, x10
    blr x1

    ldr x18, [x19, #120]
    ldp x12, x13, [x19, #192]
    mrs x14, fpcr
    mrs x15, fpsr
    cmp x12, x14
    b.eq .Lcmd_skip_fpcr
    msr fpcr, x12
.Lcmd_skip_fpcr:
    cmp x13, x15
    b.eq .Lcmd_skip_fpsr
    msr fpsr, x13
.Lcmd_skip_fpsr:
    mov sp, x29

    ldp x9, x10, [sp, #32]
    str x9, [x19, #0]
    str x10, [x19, #256]

    leave_frame 48
    .cfi_endproc
.size gw_arm64_callin_command, .-gw_arm64_callin_command

#endif
.section .note.GNU-stack,"",%progbits
