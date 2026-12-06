"""Resolve GNU signal-mask TLS on the borrowed carrier's logical TP."""


def patch_signal_masks(replace, *, arm64):
    replace(
        "nptl/Versions",
        "__gw_domain_mask_inherited;",
        "__gw_domain_mask_inherited; __gw_trial_mask_unbind;",
    )
    mask = "nptl/gw-signal-mask.inc"
    context = "nptl/gw-context-mask.inc"
    replace(
        mask,
        "typedef void (*gw_mask_observer)(uint64_t);",
        """extern void *__gw_trial_tp(void) attribute_hidden;
extern struct pthread *__gw_trial_pd(void) attribute_hidden;
extern struct trial_lifetime *__gw_trial_self_slot(void) attribute_hidden;
#undef THREAD_SELF
#define THREAD_SELF (__gw_trial_pd())

/* Initial-exec TLS offsets belong to GNU even while TPIDR_EL0 points to
   bionic. Computing the offset takes the address without reading Host TLS. */
static inline void *
gw_signal_tls_address(void *physical)
{
  uintptr_t offset = (uintptr_t) physical - (uintptr_t) __builtin_thread_pointer();
  return (void *) ((uintptr_t) __gw_trial_tp() + offset);
}
#define GW_SIGNAL_TLS(cell) (*(__typeof__(cell) *) gw_signal_tls_address(&(cell)))
#define gw_logical_mask GW_SIGNAL_TLS(gw_logical_mask)
#define gw_carrier_mask GW_SIGNAL_TLS(gw_carrier_mask)
#define gw_mask_active GW_SIGNAL_TLS(gw_mask_active)
#define gw_reserved_mask GW_SIGNAL_TLS(gw_reserved_mask)

/* The borrowed carrier keeps the physical mask of the interrupted Host
   across Guest mask changes. A native GNU child uses its own binding. */
static inline uint64_t
gw_carrier_reserved_bits(uint64_t physical)
{
  return __gw_trial_self_slot() != NULL ? physical : *gw_carrier_mask;
}

int __gw_trial_mask_unbind(void);
int __gw_trial_mask_unbind(void)
{
  if (__gw_trial_self_slot() == NULL || !gw_logical_mask)
    return EINVAL;

  gw_logical_mask = NULL;
  gw_carrier_mask = NULL;
  gw_mask_active = NULL;
  gw_reserved_mask = 0;
  return 0;
}

typedef void (*gw_mask_observer)(uint64_t);""",
    )
    replace(
        context,
        "void __gw_context_complete(void);",
        """#define gw_context_deferred_mask GW_SIGNAL_TLS(gw_context_deferred_mask)
#define __gw_context_deferred_target GW_SIGNAL_TLS(__gw_context_deferred_target)
void __gw_context_complete(void);""",
    )
    replace(
        context,
        "  uint64_t mask = gw_context_deferred_mask;",
        """  if (!__gw_context_deferred_target)
    return;
  uint64_t mask = gw_context_deferred_mask;""",
    )
    # The target SP is already installed. Preserve the context and LR around
    # the C helper, which checks the logical slot on the restored stack.
    if arm64:
        replace(
            "sysdeps/unix/sysv/linux/aarch64/setcontext.S",
            "\tadrp\tx1, :gottprel:__gw_context_deferred_target\n"
            "\tldr\tx1, [x1, #:gottprel_lo12:__gw_context_deferred_target]\n"
            "\tmrs\tx2, tpidr_el0\n"
            "\tldr\tx1, [x2, x1]\n"
            "\tcbz\tx1, 9f\n",
            "",
        )

    for file, physical in (
        (mask, "physical"),
        (context, "previous"),
        ("nptl/gw-wait-mask.inc", "state->physical"),
    ):
        replace(
            file,
            "(next & ~gw_reserved_mask) | (*gw_carrier_mask & gw_reserved_mask)"
            if file != "nptl/gw-wait-mask.inc"
            else "(requested & ~gw_reserved_mask) | (*gw_carrier_mask & gw_reserved_mask)",
            ("(next" if file != "nptl/gw-wait-mask.inc" else "(requested")
            + " & ~gw_reserved_mask) | (gw_carrier_reserved_bits("
            + physical
            + ") & gw_reserved_mask)",
        )
    replace(
        "include/gw-wait-mask.h",
        "int gw_errno = errno;",
        "int gw_errno = *__errno_location();",
    )
    for file in (mask, "nptl/gw-signal-send.inc"):
        replace(file, "int saved = errno;", "int saved = *__errno_location();")
    for file in ("pthread_kill", "pthread_sigqueue", "pthread_testcancel"):
        include = "#include <shlib-compat.h>"
        replace(
            f"nptl/{file}.c",
            include,
            include
            + "\nextern struct pthread *__gw_trial_pd(void) attribute_hidden;\n"
            + "#undef THREAD_SELF\n#define THREAD_SELF (__gw_trial_pd())",
        )
    replace(
        "setjmp/longjmp.c",
        "#include <pthreadP.h>",
        "#include <pthreadP.h>\n"
        "extern struct pthread *__gw_trial_pd(void) attribute_hidden;\n"
        "#undef THREAD_SELF\n#define THREAD_SELF (__gw_trial_pd())",
    )
