/* Included by the restricted libc build, before the local pthread_self macro.
 */
#include <limits.h>
#include <gw-carrier-slots.h>
#include <sysdep.h>

enum {
  LIFE_DRAIN = UINT_MAX - 2,
  LIFE_KEYS = UINT_MAX - 1,
  LIFE_FINISHED = UINT_MAX
};

extern int __gw_trial_tls_owner(void);
static uint64_t last_ticket;

extern int __gw_domain_free(void *);
extern void __gw_trial_tls_dtors(struct trial_lifetime *) attribute_hidden;
struct trial_lifetime *__gw_trial_self_slot(void) attribute_hidden;
bool __gw_trial_is_owner(void) attribute_hidden;
bool __gw_trial_has_slots(void) attribute_hidden;
void __gw_trial_poison(struct trial_lifetime *) attribute_hidden;
bool __gw_trial_dtor_allowed(struct trial_lifetime *) attribute_hidden;
struct pthread *__gw_trial_pd(void) attribute_hidden;

struct trial_lifetime *__gw_trial_self_slot(void) {
  return gw_trial_find(__atomic_load_n(&__gw_trial_blocks, __ATOMIC_ACQUIRE),
                       (uintptr_t)__builtin_thread_pointer());
}

bool __gw_trial_is_owner(void) {
  return __gw_trial_tls_owner() != 0;
}

static unsigned int occupied_slots;

struct pthread *__gw_trial_pd(void) {
  return gw_trial_pthread_from_tp(__gw_trial_tp());
}

bool __gw_trial_has_slots(void) {
  return occupied_slots != 0;
}

bool __gw_trial_dtor_allowed(struct trial_lifetime *slot) {
  unsigned int n = __atomic_load_n(&slot->users, __ATOMIC_ACQUIRE);
  return n > 0 && n <= LIFE_DRAIN;
}

void __gw_trial_poison(struct trial_lifetime *slot) {
  __atomic_store_n(&slot->bad_dtor, true, __ATOMIC_RELEASE);
}

static int trial_lifetime_bind(struct trial_lifetime *slot,
                               struct pthread *pd) {
  if (last_ticket == UINT64_MAX) {
    return EOVERFLOW;
  }
  slot->pd = pd;
  slot->ticket = ++last_ticket;
  occupied_slots++;
  return 0;
}

/* Only the owner inspects the unpublishing or retired descriptors. */
static struct trial_lifetime *trial_find_token(void *token) {
  for (struct gw_trial_block *block = __gw_trial_blocks; block;
       block = block->next) {
    for (size_t i = 0; i < GW_TRIAL_BLOCK_SLOTS; i++) {
      if (block->life[i].pd == token) {
        return &block->life[i];
      }
    }
  }
  return NULL;
}

uint64_t __gw_trial_ticket(void *token);

uint64_t __gw_trial_ticket(void *token) {
  if (!__gw_trial_is_owner() || !token) {
    return 0;
  }
  struct trial_lifetime *slot = trial_find_token(token);
  return slot ? slot->ticket : 0;
}

/* Registration failure leaves the descriptor unpublished and it has never
 * executed on a carrier. Only the owner can discard it. */
int __gw_trial_discard(void *token);

int __gw_trial_discard(void *token) {
  if (!__gw_trial_is_owner()) {
    return EPERM;
  }

  struct pthread *pd = token;
  if (!pd || pd == THREAD_SELF || !(pd->flags & ATTR_FLAG_GW_DOMAIN) ||
      pd->tid || pd->exiting) {
    return EINVAL;
  }
  if (trial_find_token(pd)) {
    return EBUSY;
  }

  pd->exiting = true;
  return __gw_domain_free(pd);
}

static struct trial_lifetime *current_lifetime(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = __gw_trial_self_slot();
  if (!slot || !ticket || slot->ticket != ticket || token != slot->pd ||
      INTERNAL_SYSCALL_CALL(gettid) != slot->pd->tid) {
    return NULL;
  }
  return slot;
}

int __gw_trial_enter(void *token, uint64_t ticket);

int __gw_trial_enter(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) {
    return ESRCH;
  }

  unsigned int n = __atomic_load_n(&slot->users, __ATOMIC_ACQUIRE);
  do {
    if (n >= LIFE_DRAIN - 1) {
      return EBUSY;
    }
  } while (!__atomic_compare_exchange_n(&slot->users, &n, n + 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  return 0;
}

int __gw_trial_leave(void *token, uint64_t ticket);

int __gw_trial_leave(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) {
    return ESRCH;
  }

  unsigned int n = __atomic_load_n(&slot->users, __ATOMIC_ACQUIRE);
  do {
    if (!n || n >= LIFE_DRAIN) {
      return EBUSY;
    }
  } while (!__atomic_compare_exchange_n(&slot->users, &n, n - 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  return 0;
}

int __gw_trial_finish(void *token, uint64_t ticket);

int __gw_trial_finish(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) {
    return ESRCH;
  }

  unsigned int idle = 0;
  if (!__atomic_compare_exchange_n(&slot->users, &idle, LIFE_DRAIN, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return EBUSY;
  }
  __gw_trial_tls_dtors(slot);
  __atomic_store_n(&slot->users, LIFE_KEYS, __ATOMIC_RELEASE);
  __nptl_deallocate_tsd();
  if (__atomic_load_n(&slot->bad_dtor, __ATOMIC_ACQUIRE)) {
    return ENOTSUP;
  }
  __atomic_store_n(&slot->users, LIFE_FINISHED, __ATOMIC_RELEASE);
  return 0;
}

int __gw_trial_reap(void *token, uint64_t ticket);

int __gw_trial_reap(void *token, uint64_t ticket) {
  if (!__gw_trial_is_owner()) {
    return EPERM;
  }
  struct trial_lifetime *slot = token ? trial_find_token(token) : NULL;
  if (!slot || !ticket || slot->ticket != ticket) {
    return ESRCH;
  }
  if (__atomic_load_n(&slot->users, __ATOMIC_ACQUIRE) != LIFE_FINISHED) {
    return EBUSY;
  }

  /* A vanished kernel TID proves quiescence when no explicit detach ran.
   * A recycled TID conservatively pins the retired carrier. */
  if (__atomic_load_n(&slot->mapping->physical, __ATOMIC_ACQUIRE)) {
    long status = INTERNAL_SYSCALL_CALL(tgkill, INTERNAL_SYSCALL_CALL(getpid),
                                        slot->pd->tid, 0);
    if (status != -ESRCH) {
      return status == 0 ? EBUSY : (int)-status;
    }
  }
  slot->pd->exiting = true;
  slot->pd->tid = 0;
  int error = __gw_domain_free(token);
  if (error) {
    return error;
  }

  struct gw_trial_slot *mapping = slot->mapping;
  __atomic_store_n(&mapping->physical, 0, __ATOMIC_RELEASE);
  mapping->logical = 0;
  *slot = (struct trial_lifetime){.mapping = mapping};
  occupied_slots--;
  return 0;
}
