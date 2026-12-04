"""Private normal mutex entry points for the isolated AArch64 carrier build."""


def apply(src, replace, fragments, *, expanded):
    """Install after the advanced-carrier patch in the research variant."""
    header = (fragments / "gw-trial-mutex.h").read_text()
    if expanded:
        header = header.replace(
            """  if (logical != __builtin_thread_pointer() &&
      atomic_load_relaxed(&mutex->__data.__kind) != PTHREAD_MUTEX_NORMAL) {
    return NULL;
  }""",
            """  if (logical != __builtin_thread_pointer()) {
    int kind = atomic_load_relaxed(&mutex->__data.__kind);
    if (kind != PTHREAD_MUTEX_NORMAL && kind != PTHREAD_MUTEX_RECURSIVE_NP &&
        kind != PTHREAD_MUTEX_ERRORCHECK_NP) {
      return NULL;
    }
  }""",
        )
    (src / "nptl/gw-trial-mutex.h").write_text(header)
    include = '#include "pthreadP.h"'
    for name in ("lock", "trylock", "unlock"):
        replace(
            f"nptl/pthread_mutex_{name}.c",
            include,
            include + '\n#include "gw-trial-mutex.h"',
        )

    # glibc also includes this file for an internal condvar wait/relock.
    lock = "nptl/pthread_mutex_lock.c"
    entry = "  LIBC_PROBE (mutex_entry, 1, mutex);"
    logical_self = """  struct pthread *self = trial_mutex_self (mutex);
  if (self == NULL)
    return ENOTSUP;
"""
    if not expanded:
        logical_self = (
            "#if PTHREAD_MUTEX_VERSIONS\n"
            + logical_self
            + """#else
  struct pthread *self = THREAD_SELF;
#endif
"""
        )
    replace(lock, entry, logical_self + "\n" + entry)
    tid = "pid_t id = THREAD_GETMEM (THREAD_SELF, tid);"
    needle = tid + "\n\n  if (__glibc_likely (type == PTHREAD_MUTEX_TIMED_NP))"
    replace(lock, needle, needle.replace("THREAD_SELF", "self"))

    replace(
        "nptl/pthread_mutex_trylock.c",
        tid,
        """struct pthread *self = trial_mutex_self (mutex);
  if (self == NULL)
    return ENOTSUP;
  pid_t id = THREAD_GETMEM (self, tid);""",
    )
    if expanded:
        expand(src, replace)
    else:
        forward = "  return __pthread_mutex_unlock_usercnt (mutex, 1);"
        replace(
            "nptl/pthread_mutex_unlock.c",
            forward,
            """  if (trial_mutex_self (mutex) == NULL)
    return ENOTSUP;
"""
            + forward,
        )


def expand(src, replace):
    header = '#include "pthreadP.h"'
    for file, include in (
        ("pthread_mutex_timedlock.c", header),
        ("pthread_cond_wait.c", "#include <pthreadP.h>"),
    ):
        replace(
            "nptl/" + file, include, include + '\n#include "gw-trial-mutex.h"'
        )

    guard = """  struct pthread *self = trial_mutex_self (mutex);
  if (self == NULL)
    return ENOTSUP;
"""
    timed = "nptl/pthread_mutex_timedlock.c"
    replace(
        timed,
        "  int oldval;\n  pid_t id = THREAD_GETMEM (THREAD_SELF, tid);",
        guard + "  int oldval;\n  pid_t id = THREAD_GETMEM (self, tid);",
    )
    unlock = "nptl/pthread_mutex_unlock.c"
    replace(
        unlock,
        "  int type = PTHREAD_MUTEX_TYPE (mutex);",
        guard + "  int type = PTHREAD_MUTEX_TYPE (mutex);",
    )
    path = src / unlock
    before, after = path.read_text().split(
        "libc_hidden_def (__pthread_mutex_unlock_usercnt)", 1
    )
    tid = "THREAD_GETMEM (THREAD_SELF, tid)"
    if before.count(tid) != 2:
        raise SystemExit("Unexpected simple mutex unlock implementation")
    path.write_text(
        before.replace(tid, "THREAD_GETMEM (self, tid)")
        + "libc_hidden_def (__pthread_mutex_unlock_usercnt)"
        + after
    )

    cond = "nptl/pthread_cond_wait.c"
    replace(
        cond,
        "  LIBC_PROBE (cond_wait, 2, cond, mutex);",
        guard
        + """  bool borrowed = __gw_trial_tp () != __builtin_thread_pointer ();
  if (borrowed && __condvar_get_private (atomic_load_relaxed (&cond->__data.__wrefs))
                  != FUTEX_PRIVATE)
    return ENOTSUP;
  LIBC_PROBE (cond_wait, 2, cond, mutex);""",
    )
    start = "      // Now block.\n"
    stop = "      __pthread_cleanup_pop (&buffer, 0);\n"
    original = (src / cond).read_text().split(start, 1)[1].split(stop, 1)[0]
    replace(
        cond,
        start + original + stop,
        """      if (borrowed)
        err = __futex_abstimed_wait64 (cond->__data.__g_signals + g,
                                      signals, clockid, abstime, private);
      else
        {
"""
        + "".join(
            "    " + line + "\n" if line else "\n"
            for line in (original + stop).splitlines()
        )
        + "        }\n",
    )

    # These paths use only the writer tid from the GNU TCB.
    for name, count in (("common", 3), ("trywrlock", 1), ("unlock", 1)):
        path = src / f"nptl/pthread_rwlock_{name}.c"
        content = path.read_text()
        if content.count(tid) != count:
            raise SystemExit(f"Unexpected rwlock owner accesses in {path}")
        path.write_text(
            content.replace(tid, "THREAD_GETMEM (__gw_trial_pd (), tid)")
        )
        include = header if name == "trywrlock" else "#include <pthreadP.h>"
        replace(
            f"nptl/pthread_rwlock_{name}.c",
            include,
            include
            + "\n\nextern struct pthread *__gw_trial_pd (void) attribute_hidden;",
        )
