/* Publish inside the observed Host instruction range. This interval makes
 * no calls and ends only after a successful delivery or sender failure. */
.text
.p2align 2
.global host_signal_window
.global host_signal_begin
.global host_signal_end
.hidden host_signal_window
.hidden host_signal_begin
.hidden host_signal_end
.type host_signal_window,%function
host_signal_window:
host_signal_begin:
#if defined(__x86_64__)
    xor %eax, %eax
    lock cmpxchg %esi, (%rdi)
    jne 2f
1:
    pause
    cmp (%rdi), %esi
    je 1b
2:
    ret
#else
1:
    ldaxr w2, [x0]
    cbnz w2, 3f
    stlxr w3, w1, [x0]
    cbnz w3, 1b
2:
    ldar w2, [x0]
    cmp w2, w1
    b.eq 2b
    ret
3:
    clrex
    ret
#endif
host_signal_end:
.size host_signal_window,.-host_signal_window
.section .note.GNU-stack,"",%progbits
