"""Access GNU TLS on x86-64 while the carrier retains the bionic FS base."""


def install_tcb(src, replace, fragments):
    anchor = "#endif /* __ASSEMBLER__ */\n\n#endif\t/* tls.h */"
    replace(
        "sysdeps/x86_64/nptl/tls.h",
        anchor,
        (fragments / "x86-64-tcb.inc").read_text() + "\n" + anchor,
    )
    rseq = src / "sysdeps/x86_64/64/nptl/rseq-access.h"
    original = rseq.read_text()
    logical = original.replace(
        "((struct rseq_area __seg_fs *)__rseq_offset)",
        "((struct rseq_area *)((char *)__gw_trial_tp() + __rseq_offset))",
    ).replace(
        "((volatile struct rseq_area __seg_fs *)__rseq_offset)",
        "((volatile struct rseq_area *)((char *)__gw_trial_tp() + __rseq_offset))",
    )
    rseq.write_text(
        "#if defined SHARED && IS_IN(libc)\n"
        + logical
        + "#else\n"
        + original
        + "#endif\n"
    )


def install_tls(replace, fragments):
    static = "sysdeps/x86_64/dl-tlsdesc.S"
    replace(
        static,
        "\t.text\n",
        """#include <gw-carrier-slots.h>
#ifdef SHARED
\t.pushsection .bss
\t.p2align 4
\t.globl __gw_trial_slots
\t.globl __gw_trial_local_slots
\t.hidden __gw_trial_local_slots
\t.type __gw_trial_slots,@object
\t.type __gw_trial_local_slots,@object
__gw_trial_slots:
__gw_trial_local_slots:
\t.zero 16 * GW_TRIAL_CARRIER_SLOTS
\t.size __gw_trial_slots,.-__gw_trial_slots
\t.size __gw_trial_local_slots,.-__gw_trial_local_slots
\t.popsection
#endif
\t.text
""",
    )
    entry = "_dl_tlsdesc_return:\n\t_CET_ENDBR\n\tmovq\t8(%rax), %rax\n"
    replace(
        static,
        entry,
        entry
        + "#ifdef SHARED\n"
        + (fragments / "x86-64-tlsdesc.inc").read_text()
        + "#endif\n",
    )
    # x86's public GD entry inspects the DTV in assembly before its C slow
    # path. An admitted carrier must skip that physical DTV load entirely.
    entry = "ENTRY (__tls_get_addr)\n"
    replace(
        "sysdeps/x86_64/tls_get_addr.S",
        entry,
        """#include <gw-carrier-slots.h>
"""
        + entry
        + """\tmovq\t%fs:0, %rax
\t.set .Lgw_gd_offset, 0
.rept GW_TRIAL_CARRIER_SLOTS
\tcmpq\t__gw_trial_local_slots+.Lgw_gd_offset(%rip), %rax
\tje\t1f
\t.set .Lgw_gd_offset, .Lgw_gd_offset+16
.endr
""",
    )
    entry = "__tls_get_addr_slow (tls_index *ti)\n{\n"
    replace(
        "sysdeps/x86_64/dl-tls.c",
        entry,
        entry
        + """  if (trial_logical_tp ((uintptr_t) __builtin_thread_pointer ()))
    return ___tls_get_addr (ti);
""",
    )
    # Let glibc's existing FXSAVE/XSAVE paths protect the TLSDESC caller's
    # registers on the nonstandard carrier path.
    replace(
        "sysdeps/x86_64/dl-tlsdesc-dynamic.h",
        "\tmov\t%fs:DTV_OFFSET, %RSI_LP\n"
        "\tmovq\t%rdi, -8(%rsp)\n"
        "\tmovq\tTLSDESC_ARG(%rax), %rdi\n",
        """\tmovq\t%rdi, -8(%rsp)
\tmovq\tTLSDESC_ARG(%rax), %rdi
\tmovq\t%fs:0, %rsi
\t.set .Lgw_dyn_offset, 0
.rept GW_TRIAL_CARRIER_SLOTS
\tcmpq\t__gw_trial_local_slots+.Lgw_dyn_offset(%rip), %rsi
\tje\t2f
\t.set .Lgw_dyn_offset, .Lgw_dyn_offset+16
.endr
\tmov\t%fs:DTV_OFFSET, %RSI_LP
""",
    )


def install_errno(replace):
    # Use the real GNU slot for C errno reads and inline-syscall writes.
    anchor = "extern __thread int errno attribute_tls_model_ie;"
    replace(
        "include/errno.h",
        anchor,
        anchor
        + """
#  if defined SHARED && IS_IN (libc)
#   undef errno
#   define errno (*__errno_location ())
#  endif""",
    )
    replace(
        "csu/errno-loc.c", "(uintptr_t) &errno", "(uintptr_t) &__libc_errno"
    )

    # Public syscall stubs return immediately after SYSCALL_SET_ERRNO. The
    # caller's scratch registers may be used by the GNU errno accessor.
    anchor = "  movl %eax, (%rcx)\n# else\n"
    replace(
        "sysdeps/unix/sysv/linux/x86_64/sysdep.h",
        anchor,
        """  movl %eax, (%rcx)
# elif defined SHARED && IS_IN (libc)
#  define SYSCALL_SET_ERRNO \\
  neg %eax; \\
  pushq %rax; \\
  cfi_adjust_cfa_offset (8); \\
  call HIDDEN_JUMPTARGET (__errno_location); \\
  popq %rcx; \\
  cfi_adjust_cfa_offset (-8); \\
  movl %ecx, (%rax);
# else
""",
    )


def install_context(replace):
    # Run the existing logical deferred-mask check once on the target stack.
    # Its former assembly shortcut read the bionic TLS block on a carrier.
    native_check = (
        "\tmovq\t__gw_context_deferred_target@gottpoff(%rip), %r10\n"
        "\tcmpq\t$0, %fs:(%r10)\n"
        "\tje\t9f\n"
    )
    for name in ("setcontext", "swapcontext"):
        for label in (
            "L(skip_unwind_shadow_stack):\n",
            "L(no_shstk):\n#endif\n",
        ):
            replace(
                f"sysdeps/unix/sysv/linux/x86_64/{name}.S",
                label + native_check,
                label,
            )


def install(src, replace, fragments):
    install_tcb(src, replace, fragments)
    install_tls(replace, fragments)
    install_errno(replace)
    install_context(replace)
