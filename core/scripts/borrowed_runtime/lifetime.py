"""Apply restricted carrier retirement after the base carrier fragments."""


def apply(src, replace, fragments, *, dynamic_keys, arm64):
    replace(
        "nptl/Versions",
        "__gw_trial_register;",
        "__gw_trial_register; __gw_trial_ticket; __gw_trial_discard; "
        "__gw_trial_enter; "
        "__gw_trial_leave; __gw_trial_finish; __gw_trial_reap; "
        "__gw_trial_prepare_dso; __gw_trial_release_dso;",
    )
    # Keep pthread_self/errno's shared rtld bootstrap dependency a leaf.
    # The owner-only registration code can depend on NPTL reclamation.
    self_source = (src / "nptl/pthread_self.c").read_text()
    begin = self_source.index("/* The GNU owner is the sole writer.")
    end = self_source.index("/* Expand the architecture", begin)
    register = self_source[begin:end]
    replace("nptl/pthread_self.c", register, "")
    register = register.replace(
        "  struct pthread *pd = token;",
        "  if (!__gw_trial_is_owner()) return EPERM;\n  struct pthread *pd = token;",
    )
    register = register.replace(
        "      pd->tid = tid;",
        "      int error = trial_lifetime_bind(i, pd);\n"
        "      if (error) return error;\n"
        "      pd->tid = tid;",
    )
    with (src / "nptl/gw-adopt.inc").open("a") as file:
        file.write("""
#include <gw-carrier-slots.h>
extern struct { uintptr_t physical; uintptr_t logical; } __gw_trial_slots[GW_TRIAL_CARRIER_SLOTS];
extern void *__gw_trial_tp(void) attribute_hidden;
""")
        registry = (fragments / "carrier-registry.inc").read_text()
        if not arm64:
            registry = registry.replace(
                "(struct pthread *)__gw_trial_tp() - 1", "__gw_trial_tp()"
            )
        file.write(registry)
        file.write(register)

    for file in [
        "pthread_getspecific.c",
        "pthread_setspecific.c",
        "nptl_deallocate_tsd.c",
    ]:
        path = "nptl/" + file
        content = (src / path).read_text()
        header = (
            '#include "pthreadP.h"'
            if '#include "pthreadP.h"' in content
            else "#include <pthreadP.h>"
        )
        replace(
            path,
            header,
            header
            + """
extern struct pthread *__gw_trial_pd (void) attribute_hidden;
extern int __gw_trial_self_slot (void) attribute_hidden;
#undef THREAD_SELF
#define THREAD_SELF (__gw_trial_pd ())
""",
        )
    if not dynamic_keys:
        # The lifetime-only variant cannot call GNU calloc/free on a carrier.
        # With logical ptmalloc TLS, retain glibc's own second-level table.
        replace(
            "nptl/pthread_setspecific.c",
            "  self = THREAD_SELF;",
            "  if (key >= PTHREAD_KEY_2NDLEVEL_SIZE && __gw_trial_self_slot () >= 0)\n"
            "    return key >= PTHREAD_KEYS_MAX ? EINVAL : ENOTSUP;\n"
            "  self = THREAD_SELF;",
        )
    replace(
        "stdlib/cxa_thread_atexit_impl.c",
        "static __thread struct dtor_list *tls_dtor_list;",
        (fragments / "tls-dtors.inc").read_text()
        + "\nstatic __thread struct dtor_list *tls_dtor_list;",
    )
    replace(
        "stdlib/cxa_thread_atexit_impl.c",
        "  PTR_MANGLE (func);",
        "  int i = __gw_trial_self_slot ();\n"
        "  if (i >= 0) return trial_register_dtor (i, func, obj, dso_symbol);\n"
        "  PTR_MANGLE (func);",
    )
