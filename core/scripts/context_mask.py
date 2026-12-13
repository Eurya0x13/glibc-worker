"""Route the mask operation and report native context lifetime events."""

from pathlib import Path


def defer_delivery_until_target_stack(text: str) -> str:
    point = "\tldr     x16, [x0, oPC]"
    call = (
        "\tadrp\tx1, :gottprel:__gw_context_deferred_target\n"
        "\tldr\tx1, [x1, #:gottprel_lo12:__gw_context_deferred_target]\n"
        "\tmrs\tx2, tpidr_el0\n"
        "\tldr\tx1, [x2, x1]\n"
        "\tcbz\tx1, 9f\n"
        "\tstp\tx0, x30, [sp, #-16]!\n"
        "\tbl\tHIDDEN_JUMPTARGET(__gw_context_complete)\n"
        "\tldp\tx0, x30, [sp], #16\n"
        "9:\n"
    )
    if text.count(point) != 1:
        raise SystemExit("Context-restore stack patch mismatch")
    return text.replace(point, call + point)


def preserve_swap_error_state(text: str) -> str:
    # The new preflight can fail with valid context pointers. Restore the
    # native caller state even when the target never runs.
    # x30 may now point to the saved-context return stub. Preserve the
    # caller's real return address for the syscall error path as well.
    old = "\tstp\txzr, x30, [x0, oX0 +  0 * SZREG]"
    new = old + "\n\tmov\tx10, x30"
    if text.count(old) != 1:
        raise SystemExit("Context-swap error patch mismatch")
    return text.replace(old, new)


def patch_context_masks(source: Path):
    """Patch the reviewed ARM64 get/set/swapcontext mask syscalls.

    Register, stack, floating-point, and GCS handling remains in the owning
    glibc assembly. A C wrapper around getcontext would capture a dead frame.
    The internal helper returns a pthread-style errno; negate it to retain the
    assembly's existing kernel-error path.
    """
    linux = source / "sysdeps/unix/sysv/linux/aarch64"
    for name in ("getcontext", "setcontext", "swapcontext"):
        path = linux / (name + ".S")
        text = path.read_text()
        old = (
            "\tmov\tx3, "
            + ("#_NSIG8" if name == "setcontext" else "_NSIG8")
            + "\n\tmov\tx8, SYS_ify (rt_sigprocmask)\n\tsvc\t0"
        )
        target = "x9" if name == "swapcontext" else "xzr"
        link = "x10" if name == "swapcontext" else "x30"
        new = (
            f"\tstp\tx9, {link}, [sp, #-16]!\n"
            "\tcfi_adjust_cfa_offset(16)\n"
            "\tcfi_rel_offset(x30, 8)\n"
            f"\tmov\tx3, {target}\n"
            "\tbl\tHIDDEN_JUMPTARGET(__gw_context_sigmask)\n"
            "\tldp\tx9, x30, [sp], #16\n"
            "\tcfi_adjust_cfa_offset(-16)\n"
            "\tcfi_restore(x30)\n\tneg\tx0, x0"
        )
        if text.count(old) != 1:
            raise SystemExit("Context-mask patch mismatch: " + str(path))
        text = text.replace(old, new)
        if name == "swapcontext":
            text = preserve_swap_error_state(text)
        if name == "setcontext":
            text = defer_delivery_until_target_stack(text)
        path.write_text(text)

    path = linux / "makecontext.c"
    text = path.read_text()
    include = "#include <ucontext.h>"
    finish = "  va_end (ap);"
    if text.count(include) != 1 or text.count(finish) != 1:
        raise SystemExit(
            "Context-construction patch mismatch: " + str(path)
        )
    text = text.replace(
        include,
        include
        + "\n\nextern void __gw_context_constructed (ucontext_t *) attribute_hidden;",
    )
    path.write_text(
        text.replace(finish, finish + "\n  __gw_context_constructed (ucp);")
    )
