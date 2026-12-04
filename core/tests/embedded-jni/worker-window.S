/* Publish the ready state inside the measured PC range. The asynchronous
 * handler must interrupt the GNU worker here, without a libc/JNI transition. */
.text
.p2align 2
.global worker_signal_window
.global worker_window_begin
.global worker_window_end
.hidden worker_signal_window
.hidden worker_window_begin
.hidden worker_window_end
.type worker_signal_window,%function
worker_signal_window:
worker_window_begin:
#if defined(__x86_64__)
    mov %edx, (%rdi)
1:
    pause
    cmpl $2, (%rsi)
    je 2f
    cmpl $2, (%rcx)
    jne 1b
2:
    ret
#else
    stlr w2, [x0]
1:
    ldar w4, [x1]
    cmp w4, #2
    b.eq 2f
    ldar w4, [x3]
    cmp w4, #2
    b.ne 1b
2:
    ret
#endif
worker_window_end:
.size worker_signal_window,.-worker_signal_window
.section .note.GNU-stack,"",%progbits
