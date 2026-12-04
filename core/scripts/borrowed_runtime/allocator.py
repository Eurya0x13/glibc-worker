"""Route the shared AArch64 ptmalloc TLS slots through the real GNU TCB."""


def apply(src, replace):
    """Apply only to the isolated borrowed-carrier allocator variant."""
    arena = "malloc/arena.c"
    slot = "static __thread mstate thread_arena attribute_tls_model_ie;"
    replace(
        arena,
        slot,
        slot
        + """
#if defined SHARED && IS_IN (libc)
extern void *__gw_trial_tp (void) attribute_hidden;
# define TRIAL_MALLOC_SLOT(name)                                             \\
  (*(__typeof__ (name) *) ((uintptr_t) __gw_trial_tp ()                      \\
                           + ((uintptr_t) &(name)                            \\
                              - (uintptr_t) __builtin_thread_pointer ())))
# define thread_arena TRIAL_MALLOC_SLOT (thread_arena)
#endif""",
    )
    malloc = "malloc/malloc.c"
    tcache = """static __thread tcache_perthread_struct *tcache =
  (tcache_perthread_struct *) &__tcache_dummy.inactive;"""
    replace(
        malloc,
        tcache,
        tcache
        + """
#if defined SHARED && IS_IN (libc)
# define tcache TRIAL_MALLOC_SLOT (tcache)
#endif""",
    )
    # Large mmap/free paths save the current errno, including in __libc_free.
    # The prototype already writes through __errno_location for __set_errno.
    for original in (
        "/* Preserve errno in case munmap sets it.  */\n    int err = errno;",
        "/* Preserve errno.  */\n      int err = errno;",
    ):
        replace(
            malloc,
            original,
            original.replace(
                "int err = errno;", "int err = *__errno_location ();"
            ),
        )

    # Only the adopted allocator's TLS needs this shutdown. Calling the whole
    # GNU thread freeres chain here would also enter unrelated libc TLS code.
    anchor = "libc_hidden_def (__libc_malloc)"
    replace(
        malloc,
        anchor,
        anchor
        + """
#ifdef SHARED
int __gw_trial_heap_state (void);
int
__gw_trial_heap_state (void)
{
  if (__gw_trial_tp () == __builtin_thread_pointer ())
    return -EPERM;
  return (tcache_enabled () ? 1 : 0) | (thread_arena != NULL ? 2 : 0)
         | (tcache_disabled () ? 4 : 0);
}

int __gw_trial_heap_finish (void) attribute_hidden;
int
__gw_trial_heap_finish (void)
{
  __malloc_arena_thread_freeres ();
  return __gw_trial_heap_state () == 4 ? 0 : EPROTO;
}
#endif""",
    )
    finish = (
        "  __atomic_store_n(&slot->users, LIFE_FINISHED, __ATOMIC_RELEASE);"
    )
    replace(
        "nptl/gw-adopt.inc",
        finish,
        """#ifdef SHARED
  extern int __gw_trial_heap_finish (void) attribute_hidden;
  int err = __gw_trial_heap_finish ();
  if (err) return err;
#endif
"""
        + finish,
    )
    replace(
        "malloc/Versions",
        "  GLIBC_PRIVATE {",
        "  GLIBC_PRIVATE {\n    __gw_trial_heap_state;",
    )
