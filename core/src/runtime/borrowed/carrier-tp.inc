#include <gw-carrier-slots.h>

void *__gw_trial_tp(void) attribute_hidden;

void *__gw_trial_tp(void) {
  uintptr_t physical = (uintptr_t)__builtin_thread_pointer();
  struct trial_lifetime *slot = gw_trial_find(
      __atomic_load_n(&__gw_trial_blocks, __ATOMIC_ACQUIRE), physical);
  return (void *)(slot ? slot->mapping->logical : physical);
}

/* The GNU owner is the sole writer. Publication happens after allocation. */
int __gw_trial_register(uintptr_t physical, void *token, pid_t tid);

int __gw_trial_register(uintptr_t physical, void *token, pid_t tid) {
  struct pthread *pd = token;
  if (!physical || !pd || tid <= 0 || pd->tid ||
      !(pd->flags & ATTR_FLAG_GW_DOMAIN)) {
    return EINVAL;
  }
  if (gw_trial_find(__gw_trial_blocks, physical)) {
    return EEXIST;
  }

  /* Keep blocks mapped for lock-free TLS readers. Empty slots are reused,
   * so storage grows with the peak carrier count. */
  struct gw_trial_block **link = &__gw_trial_blocks;
  struct trial_lifetime *slot = NULL;
  for (; *link && !slot; link = &(*link)->next) {
    for (size_t i = 0; i < GW_TRIAL_BLOCK_SLOTS; i++) {
      if (!(*link)->life[i].pd) {
        slot = &(*link)->life[i];
        break;
      }
    }
  }
  if (!slot) {
    struct gw_trial_block *block = calloc(1, sizeof *block);
    if (!block) {
      return ENOMEM;
    }
    for (size_t i = 0; i < GW_TRIAL_BLOCK_SLOTS; i++) {
      block->life[i].mapping = &block->slots[i];
    }
    __atomic_store_n(link, block, __ATOMIC_RELEASE);
    slot = &block->life[0];
  }

  pd->tid = tid;
  slot->pd = pd;
  slot->mapping->logical = (uintptr_t)TLS_TPADJ(pd);
  __atomic_store_n(&slot->mapping->physical, physical, __ATOMIC_RELEASE);
  return 0;
}
