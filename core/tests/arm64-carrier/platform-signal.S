.text
.global test_platform_host
.type test_platform_host,%function
test_platform_host:
    stp x18, x30, [sp, #-16]!
    mov x18, x3
    mov x8, #131                 /* tgkill(pid, tid, signal) */
    svc #0
    cbnz x0, 1f
    mov x0, x18
1:
    ldp x18, x30, [sp], #16
    ret
.size test_platform_host,.-test_platform_host

.global test_platform_swap
.type test_platform_swap,%function
test_platform_swap:
    stp x18, x30, [sp, #-16]!
    mov x18, x2
    bl domain_swap
    mov x0, x18
    ldp x18, x30, [sp], #16
    ret
.size test_platform_swap,.-test_platform_swap

.global test_platform_execute
.type test_platform_execute,%function
test_platform_execute:
    stp x18, x30, [sp, #-16]!
    mov x18, x2
    bl signal_guest_execute
    ldp x18, x30, [sp], #16
    ret
.size test_platform_execute,.-test_platform_execute

.global test_borrowed_platform_swap
.type test_borrowed_platform_swap,%function
test_borrowed_platform_swap:
    stp x18, x30, [sp, #-16]!
    mov x18, x3
    bl gw_borrowed_platform_swap
    mov x0, x18
    ldp x18, x30, [sp], #16
    ret
.size test_borrowed_platform_swap,.-test_borrowed_platform_swap

.global test_platform_handler
.type test_platform_handler,%function
test_platform_handler:
    hint #34                     /* BTI c */
    mov x3, x18
    b test_platform_record
.size test_platform_handler,.-test_platform_handler

.section .note.GNU-stack,"",%progbits
