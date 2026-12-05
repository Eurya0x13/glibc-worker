/* Included by the restricted libc build, before the local pthread_self macro. */
#include <limits.h>
#include <gw-carrier-slots.h>
#include <sysdep.h>

enum { LIFE_DRAIN = UINT_MAX - 2, LIFE_KEYS = UINT_MAX - 1, LIFE_FINISHED = UINT_MAX };

struct trial_lifetime {
  struct pthread *pd;
  uint64_t ticket;
  unsigned int users;
  bool bad_dtor;
};

static struct trial_lifetime life[GW_TRIAL_CARRIER_SLOTS];
extern int __gw_trial_tls_owner(void);
static uint64_t last_ticket;

extern int __gw_domain_free(void *);
extern void __gw_trial_tls_dtors(unsigned int) attribute_hidden;
int __gw_trial_self_slot(void) attribute_hidden;
bool __gw_trial_is_owner(void) attribute_hidden;
bool __gw_trial_has_slots(void) attribute_hidden;
void __gw_trial_poison(int) attribute_hidden;
bool __gw_trial_dtor_allowed(int) attribute_hidden;
struct pthread *__gw_trial_pd(void) attribute_hidden;

int __gw_trial_self_slot(void) {
  uintptr_t physical = (uintptr_t)__builtin_thread_pointer();
  for (int i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (__atomic_load_n(&__gw_trial_slots[i].physical, __ATOMIC_ACQUIRE) ==
        physical) {
      return i;
    }
  }
  return -1;
}

bool __gw_trial_is_owner(void) {
  return __gw_trial_tls_owner() != 0;
}

bool __gw_trial_has_slots(void) {
  for (int i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (life[i].pd) {
      return true;
    }
  }
  return false;
}

struct pthread *__gw_trial_pd(void) {
  return (struct pthread *)__gw_trial_tp() - 1;
}

bool __gw_trial_dtor_allowed(int index) {
  unsigned int n = __atomic_load_n(&life[index].users, __ATOMIC_ACQUIRE);
  return n > 0 && n <= LIFE_DRAIN;
}

void __gw_trial_poison(int index) {
  __atomic_store_n(&life[index].bad_dtor, true, __ATOMIC_RELEASE);
}

static int trial_lifetime_bind(size_t i, struct pthread *pd) {
  if (last_ticket == UINT64_MAX) {
    return EOVERFLOW;
  }
  life[i] = (struct trial_lifetime){.pd = pd, .ticket = ++last_ticket};
  return 0;
}

uint64_t __gw_trial_ticket(void *token);
uint64_t __gw_trial_ticket(void *token) {
  if (!__gw_trial_is_owner() || !token) {
    return 0;
  }
  for (int i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (life[i].pd == token) {
      return life[i].ticket;
    }
  }
  return 0;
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
  for (int i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (life[i].pd == pd) {
      return EBUSY;
    }
  }

  pd->exiting = true;
  return __gw_domain_free(pd);
}

static struct trial_lifetime *current_lifetime(void *token, uint64_t ticket) {
  int i = __gw_trial_self_slot();
  if (i < 0 || !ticket || life[i].ticket != ticket || token != life[i].pd ||
      INTERNAL_SYSCALL_CALL(gettid) != life[i].pd->tid) {
    return NULL;
  }
  return &life[i];
}

int __gw_trial_enter(void *token, uint64_t ticket);
int __gw_trial_enter(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) return ESRCH;

  unsigned int n = __atomic_load_n(&slot->users, __ATOMIC_ACQUIRE);
  do {
    if (n >= LIFE_DRAIN - 1) return EBUSY;
  } while (!__atomic_compare_exchange_n(&slot->users, &n, n + 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  return 0;
}

int __gw_trial_leave(void *token, uint64_t ticket);
int __gw_trial_leave(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) return ESRCH;

  unsigned int n = __atomic_load_n(&slot->users, __ATOMIC_ACQUIRE);
  do {
    if (!n || n >= LIFE_DRAIN) return EBUSY;
  } while (!__atomic_compare_exchange_n(&slot->users, &n, n - 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  return 0;
}

int __gw_trial_finish(void *token, uint64_t ticket);
int __gw_trial_finish(void *token, uint64_t ticket) {
  struct trial_lifetime *slot = current_lifetime(token, ticket);
  if (!slot) return ESRCH;

  unsigned int idle = 0;
  if (!__atomic_compare_exchange_n(&slot->users, &idle, LIFE_DRAIN, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return EBUSY;
  }
  __gw_trial_tls_dtors(slot - life);
  __atomic_store_n(&slot->users, LIFE_KEYS, __ATOMIC_RELEASE);
  __nptl_deallocate_tsd();
  if (__atomic_load_n(&slot->bad_dtor, __ATOMIC_ACQUIRE)) return ENOTSUP;
  __atomic_store_n(&slot->users, LIFE_FINISHED, __ATOMIC_RELEASE);
  return 0;
}

int __gw_trial_reap(void *token, uint64_t ticket);
int __gw_trial_reap(void *token, uint64_t ticket) {
  if (!__gw_trial_is_owner()) return EPERM;
  if (!ticket || !token) return ESRCH;

  for (int i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    struct trial_lifetime *slot = &life[i];
    if (slot->pd != token || slot->ticket != ticket) continue;
    if (__atomic_load_n(&slot->users, __ATOMIC_ACQUIRE) != LIFE_FINISHED) {
      return EBUSY;
    }

    /* Host pthread_join precedes this call. A vanished kernel TID rules out
     * pending handlers or callbacks on the old carrier independently of its
     * cooperative admission counter. A recycled TID conservatively pins it. */
    long status = INTERNAL_SYSCALL_CALL(tgkill, INTERNAL_SYSCALL_CALL(getpid),
                                        slot->pd->tid, 0);
    if (status != -ESRCH) return status == 0 ? EBUSY : (int)-status;
    slot->pd->exiting = true;
    slot->pd->tid = 0;
    int error = __gw_domain_free(token);
    if (error) return error;

    __atomic_store_n(&__gw_trial_slots[i].physical, 0, __ATOMIC_RELEASE);
    __gw_trial_slots[i].logical = 0;
    *slot = (struct trial_lifetime){0};
    return 0;
  }
  return ESRCH;
}
