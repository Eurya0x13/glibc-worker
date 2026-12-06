#include "borrowed-platform-layout.h"

.text

// Linux arm64 ucontext offsets and the shared carrier layout are checked by
// borrowed-platform.c. The kernel masks the prefix, including nested signals.
.global gw_borrowed_platform_signal
.hidden gw_borrowed_platform_signal
.type gw_borrowed_platform_signal,%function
gw_borrowed_platform_signal:
    .cfi_startproc
    hint #34
    stp x19, x20, [sp, #-64]!
    .cfi_def_cfa_offset 64
    .cfi_offset x19, -64
    .cfi_offset x20, -56
    stp x21, x22, [sp, #16]
    .cfi_offset x21, -48
    .cfi_offset x22, -40
    stp x23, x30, [sp, #32]
    .cfi_offset x23, -32
    .cfi_offset x30, -24
    mov x23, sp
    .cfi_def_cfa x23, 64
    mov w19, w0
    mov x20, x1
    mov x21, x2
    adrp x9, gw_borrowed_platform_actions
    add x9, x9, :lo12:gw_borrowed_platform_actions
    add x9, x9, x19, lsl #5
    ldp x22, x10, [x9]
    ldr x11, [x9, #24]
    ldr x12, [x21, #40]
    orr x11, x11, x12
    tbnz x10, #30, .Lsave_mask             // SA_NODEFER
    sub x9, x19, #1
    mov x10, #1
    lsl x10, x10, x9
    orr x11, x11, x10
.Lsave_mask:
    str x11, [x23, #48]

    adrp x9, gw_borrowed_platform_blocks
    add x9, x9, :lo12:gw_borrowed_platform_blocks
    ldar x9, [x9]
    mrs x11, tpidr_el0
.Lcarrier_block:
    cbz x9, .Lforward
.rept GW_PLATFORM_BLOCK_SIZE
    ldar x10, [x9]
    cmp x10, x11
    b.eq .Lcarrier_found
    add x9, x9, #GW_PLATFORM_CARRIER_SIZE
.endr
    ldar x9, [x9]
    b .Lcarrier_block
.Lcarrier_found:

    // A suspended Host stack and the signal alternate stack already carry
    // a live Host x18, except during the architectural switch window.
    ldp x10, x11, [x21, #432]              // interrupted sp, pc
    mov w14, wzr
    adrp x12, gw_domain_switch_begin
    add x12, x12, :lo12:gw_domain_switch_begin
    adrp x13, gw_domain_switch_end
    add x13, x13, :lo12:gw_domain_switch_end
    cmp x11, x12
    b.lo .Lcheck_platform_window
    cmp x11, x13
    b.hs .Lcheck_platform_window
    mov w14, #2                           // incomplete switch
.Lcheck_platform_window:
    adrp x12, gw_domain_arm64_stack_moved
    add x12, x12, :lo12:gw_domain_arm64_stack_moved
    adrp x13, gw_domain_arm64_platform_loaded
    add x13, x13, :lo12:gw_domain_arm64_platform_loaded
    cmp x11, x12
    b.lo .Lcheck_stack
    cmp x11, x13
    b.lo .Lrestore_platform
.Lcheck_stack:
    ldp x12, x13, [x9, #16]                // Host ordinary stack bounds
    cmp x10, x12
    b.lo .Lcheck_alternate
    cmp x10, x13
    b.lo .Lselect_fault
.Lcheck_alternate:
    ldp x12, x13, [x9, #32]                // Host alternate (including autodisarm)
    cmp x10, x12
    b.lo .Lrestore_platform
    cmp x10, x13
    b.lo .Lselect_fault

.Lrestore_platform:
    cmp w14, #0
    cinc w14, w14, eq                     // Guest, or incomplete switch
    ldr x11, [x9, #8]
    ldr x18, [x11, #120]
    ldp x12, x13, [x11, #192]
    msr fpcr, x12
    msr fpsr, x13

    // If the kernel used the Guest's ordinary stack, move the Host handler
    // onto the suspended Host stack. Nested arrivals then see live Host x18.
    ldp x12, x13, [x9, #16]
    cmp x23, x12
    b.lo .Lcheck_entry_alternate
    cmp x23, x13
    b.lo .Lselect_fault
.Lcheck_entry_alternate:
    ldp x12, x13, [x9, #32]
    cmp x23, x12
    b.lo .Luse_host_stack
    cmp x23, x13
    b.lo .Lselect_fault
.Luse_host_stack:
    ldr x12, [x11]
    mov sp, x12

.Lselect_fault:
    cbz w14, .Lforward
    ldr w9, [x20, #8]                     // siginfo.si_code
    cmp w9, #0
    b.le .Lforward
    mov w0, w19
    mov x1, x20
    mov x2, x21
    mov w3, w14
    bl gw_borrowed_platform_fault
    cbnz w0, .Lreturn

.Lforward:
    mov x0, #2                            // SIG_SETMASK
    add x1, x23, #48
    mov x2, xzr
    mov x3, #8
    mov x8, #135                          // rt_sigprocmask
    svc #0
    cbnz x0, .Lfatal

    mov w0, w19
    mov x1, x20
    mov x2, x21
    blr x22
.Lreturn:
    mov sp, x23
    .cfi_def_cfa sp, 64
    ldp x23, x30, [sp, #32]
    ldp x21, x22, [sp, #16]
    ldp x19, x20, [sp], #64
    .cfi_def_cfa_offset 0
    ret
.Lfatal:
    mov x0, #125
    mov x8, #94                           // exit_group
    svc #0
    brk #0
    .cfi_endproc
.size gw_borrowed_platform_signal,.-gw_borrowed_platform_signal

.section .note.GNU-stack,"",%progbits
