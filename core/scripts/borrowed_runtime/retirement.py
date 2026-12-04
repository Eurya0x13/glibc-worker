"""Add explicit, carrier-owned detach after signal and TLS retirement."""


def patch_retirement(replace):
    registry = "nptl/gw-adopt.inc"
    replace(
        "nptl/Versions",
        "__gw_trial_reap;",
        "__gw_trial_reap; __gw_trial_detach;",
    )
    symbol = "int __gw_trial_reap(void *token, uint64_t ticket);"
    replace(
        registry,
        symbol,
        """/* The caller has retired its signal handlers and finished TLS teardown.
 * Withdraw its physical TP before the owner can reclaim the descriptor.
 * The owner alone clears the occupied lifetime slot after reclamation. */
int __gw_trial_detach(void *token, uint64_t ticket);
int __gw_trial_detach(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) return ESRCH;
  if (__atomic_load_n(&slot->users, __ATOMIC_ACQUIRE) != LIFE_FINISHED)
    return EBUSY;

  __atomic_store_n(&__gw_trial_slots[slot - life].physical, 0, __ATOMIC_RELEASE);
  return 0;
}

"""
        + symbol,
    )
    begin = "    long status = INTERNAL_SYSCALL_CALL(tgkill, INTERNAL_SYSCALL_CALL(getpid),"
    end = "    if (status != -ESRCH) return status == 0 ? EBUSY : (int)-status;"
    replace(
        registry,
        begin
        + "\n                                        slot->pd->tid, 0);\n"
        + end,
        """    if (__atomic_load_n(&__gw_trial_slots[i].physical, __ATOMIC_ACQUIRE)) {
      long status = INTERNAL_SYSCALL_CALL(tgkill, INTERNAL_SYSCALL_CALL(getpid),
                                          slot->pd->tid, 0);
      if (status != -ESRCH) return status == 0 ? EBUSY : (int)-status;
    }""",
    )
    replace(
        registry,
        "    if (!__gw_trial_slots[i].physical) {",
        "    if (!life[i].pd) {",
    )
    replace(
        registry,
        "if (__gw_trial_slots[i].physical == physical)",
        "if (__atomic_load_n(&__gw_trial_slots[i].physical, __ATOMIC_ACQUIRE) == physical)",
    )
