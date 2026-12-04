"""Prepare dynamic TLS for borrowed threads in the ARM64 GNU loader."""


def apply_owner(replace, fragments):
    """Install the immutable bootstrap owner identity into the prototype rtld."""
    before = "static void *\ninit_tls (size_t naudit)"
    replace(
        "elf/rtld.c",
        before,
        (fragments / "rtld-bootstrap.inc").read_text() + "\n" + before,
    )
    anchor = "  call_tls_init_tp (tcbp);\n  __rtld_tls_init_tp_called = true;"
    replace(
        "elf/rtld.c",
        anchor,
        """  call_tls_init_tp (tcbp);
  trial_owner_physical = (uintptr_t) __builtin_thread_pointer ();
  trial_owner_tid = INTERNAL_SYSCALL_CALL (gettid);
  __rtld_tls_init_tp_called = true;""",
    )
    replace(
        "elf/Versions",
        "__gw_trial_tls_prepare;",
        "__gw_trial_tls_owner; __gw_trial_tls_prepare;",
    )


def apply(src, replace, fragments, *, arm64):
    """Apply after the two-slot static TLSDESC variant has been installed."""
    mod = "elf/dl-tls.c"
    path = src / mod
    s = path.read_text()
    first = s.index("struct link_map *\n_dl_update_slotinfo (")
    last = s.index("/* Adjust the TLS variable", first)
    native = s[first:last]
    body = (
        native.replace(
            "struct link_map *\n_dl_update_slotinfo (unsigned long int req_modid, size_t new_gen)",
            """static struct link_map *
update_slotinfo_for (unsigned long int req_modid, size_t new_gen,
                     struct pthread *pd)""",
        )
        .replace("THREAD_DTV ()", "GET_DTV (TLS_TPADJ (pd))")
        .replace("THREAD_SELF", "pd")
        .replace(
            "INSTALL_NEW_DTV (dtv)", "INSTALL_DTV (TLS_TPADJ (pd), &dtv[-1])"
        )
    )
    # Dynamic allocation/free still executes with the owner thread's own TP.
    replace(
        mod,
        native,
        body
        + """struct link_map *
_dl_update_slotinfo (unsigned long int req_modid, size_t new_gen)
{
  return update_slotinfo_for (req_modid, new_gen, THREAD_SELF);
}

""",
    )
    # Factor the target TP out of the *static block address computation*.
    # All of the GNU allocation, initialization and load-lock handling is reused.
    tail = "tls_get_addr_tail (tls_index *ti, dtv_t *dtv, struct link_map *the_map)"
    replace(
        mod,
        tail,
        "tls_get_addr_tail_for (tls_index *ti, dtv_t *dtv, struct link_map *the_map,\n                       struct pthread *pd)",
    )
    replace(
        mod,
        "(char *) THREAD_SELF + the_map->l_tls_offset + TLS_PRE_TCB_SIZE",
        "(char *) pd + the_map->l_tls_offset + TLS_PRE_TCB_SIZE",
    )
    replace(
        mod,
        "(char *) THREAD_SELF - the_map->l_tls_offset",
        "(char *) pd - the_map->l_tls_offset",
    )
    anchor = "static struct link_map *\n__attribute_noinline__\nupdate_get_addr"
    file = (fragments / "rtld-owner.inc").read_text()
    if not arm64:
        file = file.replace("(struct pthread *) tp - 1", "tp")
    replace(
        mod,
        anchor,
        """static void *
tls_get_addr_tail (tls_index *ti, dtv_t *dtv, struct link_map *the_map)
{
  return tls_get_addr_tail_for (ti, dtv, the_map, THREAD_SELF);
}

"""
        + file
        + "\n"
        + anchor,
    )
    signature = "__tls_get_addr (tls_index *ti)\n{\n"
    replace(
        mod,
        signature,
        signature
        + """  void *tp = trial_logical_tp ((uintptr_t) __builtin_thread_pointer ());
  if (__glibc_unlikely (tp != NULL))
    {
      void *base = trial_published_block (tp, ti->ti_module);
      if (base == NULL)
        _dl_fatal_printf ("shadow TLS: unprepared carrier access\\n");
      return tls_get_addr_adjust (base, ti);
    }

""",
    )
    if arm64:
        install_arm64_assembly(replace, fragments)
    replace(
        "elf/Versions",
        "__gw_trial_slots;",
        "__gw_trial_tls_prepare; __gw_trial_tls_check; __gw_trial_slots;",
    )
    apply_owner(replace, fragments)


def install_arm64_assembly(replace, fragments):
    asm = "sysdeps/aarch64/dl-tlsdesc.S"
    replace(
        asm,
        "__gw_trial_slots:\n.Ltrial_slots:",
        "__gw_trial_slots:\n\t.hidden __gw_trial_local_slots\n\t.global __gw_trial_local_slots\n__gw_trial_local_slots:\n.Ltrial_slots:",
    )
    replace(
        asm,
        "\tldr\tx0, [x4, TCBHEAD_DTV]",
        (fragments / "tlsdesc-dynamic.inc").read_text().rstrip(),
    )
    replace(
        asm,
        "\tldr\tx0, [x0] /* Load val member of DTV entry.  */",
        "\tldr\tx0, [x0] /* Load val member of DTV entry.  */\n\tcbz\tx0, 2f",
    )
    # Compare the loader's own generation, without a second published copy.
    sym = "sysdeps/aarch64/tlsdesc.sym"
    replace(
        sym,
        "DTV_COUNTER\t\toffsetof(dtv_t, counter)",
        """DTV_COUNTER		offsetof(dtv_t, counter)
GW_DTV_CAPACITY          ((long) offsetof(dtv_t, counter) - (long) sizeof(dtv_t))""",
    )
    replace(
        asm,
        '#include "tlsdesc.h"',
        '#include "tlsdesc.h"\n#include <rtld-global-offsets.h>',
    )
    replace(
        "sysdeps/aarch64/rtld-global-offsets.sym",
        "GL_offsetof (dl_aarch64_gcs)",
        "GL_offsetof (dl_aarch64_gcs)\nGW_TLS_GENERATION GL_offsetof (dl_tls_generation)",
    )
