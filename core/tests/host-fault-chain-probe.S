.text
.p2align 2
.global gw_test_fault
.global gw_test_fault_pc
.global gw_test_fault_resume
#if defined(__x86_64__)
.type gw_test_fault,@function
gw_test_fault:
gw_test_fault_pc:
    ud2
gw_test_fault_resume:
    mov $83, %eax
    ret
#elif defined(__aarch64__)
.type gw_test_fault,%function
gw_test_fault:
gw_test_fault_pc:
    udf #0
gw_test_fault_resume:
    mov w0, #83
    ret
#else
#error Unsupported signal test architecture
#endif
.size gw_test_fault,.-gw_test_fault
#if defined(__x86_64__)
.p2align 2
.global gw_test_fpe, gw_test_fpe_pc, gw_test_fpe_resume
.type gw_test_fpe,@function
gw_test_fpe:
    sub $16, %rsp
    stmxcsr (%rsp)
    mov (%rsp), %eax
    /* Clear accrued exceptions and unmask invalid-operation traps. */
    and $~0xbf, %eax
    mov %eax, 4(%rsp)
    ldmxcsr 4(%rsp)
    xorps %xmm0, %xmm0
gw_test_fpe_pc:
    divss %xmm0, %xmm0
gw_test_fpe_resume:
    ldmxcsr (%rsp)
    add $16, %rsp
    mov $83, %eax
    ret
.size gw_test_fpe,.-gw_test_fpe

.global gw_test_syscall, gw_test_syscall_return, gw_test_syscall_end
.type gw_test_syscall,@function
gw_test_syscall:
    mov $39, %eax
    syscall
gw_test_syscall_return:
    ret
gw_test_syscall_end:
.size gw_test_syscall,.-gw_test_syscall
#endif
.section .note.GNU-stack,"",%progbits
