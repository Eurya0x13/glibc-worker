/* The x86-64 GNU descriptor starts at its logical TP. Bionic keeps %fs. */
#if defined SHARED && IS_IN(libc)
extern void *__gw_trial_tp(void) attribute_hidden;

#undef THREAD_SELF
#define THREAD_SELF ((struct pthread *)__gw_trial_tp())

#undef THREAD_GETMEM
#define THREAD_GETMEM(descr, member) (THREAD_SELF->member)
#undef THREAD_GETMEM_VOLATILE
#define THREAD_GETMEM_VOLATILE(descr, member) \
  (((volatile struct pthread *)__gw_trial_tp())->member)
#undef THREAD_GETMEM_NC
#define THREAD_GETMEM_NC(descr, member, idx) (THREAD_SELF->member[idx])
#undef THREAD_SETMEM
#define THREAD_SETMEM(descr, member, value) (THREAD_SELF->member = (value))
#undef THREAD_SETMEM_NC
#define THREAD_SETMEM_NC(descr, member, idx, value) \
  (THREAD_SELF->member[idx] = (value))

#undef THREAD_GSCOPE_RESET_FLAG
#define THREAD_GSCOPE_RESET_FLAG()                                        \
  do {                                                                    \
    int *flag = &THREAD_SELF->header.gscope_flag;                         \
    if (__atomic_exchange_n(flag, THREAD_GSCOPE_FLAG_UNUSED,              \
                            __ATOMIC_RELEASE) == THREAD_GSCOPE_FLAG_WAIT) \
      lll_futex_wake(flag, 1, LLL_PRIVATE);                               \
  } while (0)
#endif
