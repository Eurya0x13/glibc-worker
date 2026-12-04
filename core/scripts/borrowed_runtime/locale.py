"""Adapt the strtol locale lookup in the restricted AArch64 shared libc."""


def apply(src, replace, *, expanded):
    if expanded:
        patch_locale_tls(replace)
        return
    replace(
        "stdlib/strtol.c",
        "#include <locale/localeinfo.h>",
        """#include <locale/localeinfo.h>

#if defined SHARED && IS_IN (libc)
extern void *__gw_trial_tp (void) attribute_hidden;

/* This object has initial-exec TLS.  Keep its GNU offset but evaluate
   the load against the logical GNU TP.  The stored locale_t comes from
   the ordinary glibc TLS initializer (or the native owner's uselocale).  */
static inline locale_t
gw_strtol_current_locale (void)
{
  uintptr_t offset = (uintptr_t) &__libc_tsd_LOCALE
                     - (uintptr_t) __builtin_thread_pointer ();
  return *(locale_t *) ((uintptr_t) __gw_trial_tp () + offset);
}

# undef _NL_CURRENT_LOCALE
# define _NL_CURRENT_LOCALE gw_strtol_current_locale ()
#endif""",
    )
    replace(
        "locale/uselocale.c",
        "  locale_t oldloc = _NL_CURRENT_LOCALE;",
        """#if defined SHARED && IS_IN (libc)
  extern void *__gw_trial_tp (void) attribute_hidden;
  if (__gw_trial_tp () != __builtin_thread_pointer ())
    {
      /* A fresh carrier always has the global locale.  Changing it would
         also have to maintain glibc's three per-thread ctype caches.  */
      if (newloc == NULL || newloc == LC_GLOBAL_LOCALE)
        return LC_GLOBAL_LOCALE;
      __set_errno (ENOTSUP);
      return NULL;
    }
#endif

  locale_t oldloc = _NL_CURRENT_LOCALE;""",
    )
    replace(
        "locale/uselocale.c",
        "#include <locale.h>",
        "#include <errno.h>\n#include <locale.h>",
    )


def patch_locale_tls(replace):
    # glibc's shared-locale accessors already use _NL_CURRENT_LOCALE.
    # Preserve their existing ELF TLS variables and convert the addresses.
    replace(
        "locale/localeinfo.h",
        "  attribute_hidden attribute_tls_model_ie;\n\n/* For static linking",
        """  attribute_hidden attribute_tls_model_ie;

#if defined SHARED && IS_IN (libc)
extern void *__gw_trial_tp (void) attribute_hidden;
# define GW_LOCALE_SLOT(name)                                                \\
  (*(__typeof__ (name) *) ((uintptr_t) __gw_trial_tp ()                       \\
                           + ((uintptr_t) &(name)                             \\
                              - (uintptr_t) __builtin_thread_pointer ())))
# undef _NL_CURRENT_LOCALE
# define _NL_CURRENT_LOCALE GW_LOCALE_SLOT (__libc_tsd_LOCALE)
#else
# define GW_LOCALE_SLOT(name) (name)
#endif

/* For static linking""",
    )
    replace(
        "locale/uselocale.c",
        "      __libc_tsd_LOCALE = locobj;",
        "      _NL_CURRENT_LOCALE = locobj;",
    )
    for name in ("B", "TOLOWER", "TOUPPER"):
        slot = "__libc_tsd_CTYPE_" + name
        replace(
            "include/ctype.h",
            f"  return &{slot};",
            f"  return &GW_LOCALE_SLOT ({slot});",
        )
        replace(
            "locale/uselocale.c",
            f"      {slot} =",
            f"      GW_LOCALE_SLOT ({slot}) =",
        )
