/* Set only by init_tls, before any app or Guest code can reserve a slot.
   This function must reject foreign threads without reading their GNU TCB. */
static uintptr_t trial_owner_physical;
static pid_t trial_owner_tid;

int __gw_trial_tls_owner (void);
int
__gw_trial_tls_owner (void)
{
  return trial_owner_physical != 0
         && (uintptr_t) __builtin_thread_pointer () == trial_owner_physical
         && INTERNAL_SYSCALL_CALL (gettid) == trial_owner_tid;
}
