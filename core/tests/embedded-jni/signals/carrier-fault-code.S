/* Each routine returns a sentinel after resuming its original signal frame. */
#if defined(__x86_64__)
#include <asm/unistd.h>
.text
.p2align 2
.macro probe name
    .globl gw_fault_\name
    .hidden gw_fault_\name
    .type gw_fault_\name,@function
gw_fault_\name:
.endm
.macro mark name, suffix
    .globl gw_fault_\name\()_\suffix
    .hidden gw_fault_\name\()_\suffix
gw_fault_\name\()_\suffix:
.endm
.macro finish name
    mov $83, %eax
    ret
    .size gw_fault_\name,.-gw_fault_\name
.endm

probe read
mark read, pc
    mov (%rdi), %rax
mark read, resume
    finish read

probe illegal
mark illegal, pc
    ud2
mark illegal, resume
    finish illegal

probe breakpoint
    int3
mark breakpoint, pc
mark breakpoint, resume
    finish breakpoint

probe floating
    sub $16, %rsp
    stmxcsr (%rsp)
    mov (%rsp), %eax
    /* Clear the accrued exceptions and unmask invalid operation. */
    and $~0xbf, %eax
    mov %eax, 4(%rsp)
    ldmxcsr 4(%rsp)
    xorps %xmm0, %xmm0
mark floating, pc
    divss %xmm0, %xmm0
mark floating, resume
    ldmxcsr (%rsp)
    add $16, %rsp
    finish floating

probe syscall
    mov $__NR_getppid, %eax
    syscall
mark syscall, pc
    finish syscall
#else
.text
.p2align 2
.global gw_fault_read
.global gw_fault_read_pc
.global gw_fault_read_resume
.hidden gw_fault_read
.hidden gw_fault_read_pc
.hidden gw_fault_read_resume
.type gw_fault_read,%function
gw_fault_read:
gw_fault_read_pc:
    ldr x0, [x0]
gw_fault_read_resume:
    mov w0, #83
    ret
.size gw_fault_read,.-gw_fault_read

.global gw_fault_illegal
.global gw_fault_illegal_pc
.global gw_fault_illegal_resume
.hidden gw_fault_illegal
.hidden gw_fault_illegal_pc
.hidden gw_fault_illegal_resume
.type gw_fault_illegal,%function
gw_fault_illegal:
gw_fault_illegal_pc:
    udf #0
gw_fault_illegal_resume:
    mov w0, #83
    ret
.size gw_fault_illegal,.-gw_fault_illegal

.global gw_fault_breakpoint
.global gw_fault_breakpoint_pc
.global gw_fault_breakpoint_resume
.hidden gw_fault_breakpoint
.hidden gw_fault_breakpoint_pc
.hidden gw_fault_breakpoint_resume
.type gw_fault_breakpoint,%function
gw_fault_breakpoint:
gw_fault_breakpoint_pc:
    brk #0x123
gw_fault_breakpoint_resume:
    mov w0, #83
    ret
.size gw_fault_breakpoint,.-gw_fault_breakpoint

.global gw_fault_floating
.global gw_fault_floating_pc
.global gw_fault_floating_resume
.hidden gw_fault_floating
.hidden gw_fault_floating_pc
.hidden gw_fault_floating_resume
.type gw_fault_floating,%function
gw_fault_floating:
    fmov d0, xzr
gw_fault_floating_pc:
    fdiv d0, d0, d0
gw_fault_floating_resume:
    mov w0, #83
    ret
.size gw_fault_floating,.-gw_fault_floating

#include <asm/unistd.h>
.global gw_fault_floating_control
.global gw_fault_floating_control_pc
.hidden gw_fault_floating_control
.hidden gw_fault_floating_control_pc
.type gw_fault_floating_control,%function
gw_fault_floating_control:
    mov x4, x0
    mov x8, #__NR_getpid
    svc #0
    mov x9, x0
    mov x8, #__NR_gettid
    svc #0
    mov x1, x0
    mov x0, x9
    mov x2, #8
    mov x3, x4
    mov x8, #__NR_rt_tgsigqueueinfo
    svc #0
gw_fault_floating_control_pc:
    cbnz x0, 1f
    mov w0, #83
1:
    ret
.size gw_fault_floating_control,.-gw_fault_floating_control

.global gw_fault_syscall
.global gw_fault_syscall_pc
.hidden gw_fault_syscall
.hidden gw_fault_syscall_pc
.type gw_fault_syscall,%function
gw_fault_syscall:
    mov x8, #__NR_getppid
    svc #0
gw_fault_syscall_pc:
    mov w0, #83
    ret
.size gw_fault_syscall,.-gw_fault_syscall
#endif
.section .note.GNU-stack,"",%progbits
