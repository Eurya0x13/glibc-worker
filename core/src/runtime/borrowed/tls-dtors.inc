/* Included by cxa_thread_atexit_impl.c only in the restricted experiment.
 * The owner pins one known C++ DSO. Carrier metadata uses direct anonymous
 * mappings: GNU calloc/free and their untargeted IE TLS never run on bionic. */
#include <errno.h>
#include <gw-carrier-slots.h>
#include <sys/mman.h>
#include <sysdep.h>

extern struct trial_lifetime *__gw_trial_self_slot(void) attribute_hidden;
extern bool __gw_trial_is_owner(void) attribute_hidden;
extern bool __gw_trial_has_slots(void) attribute_hidden;
extern void __gw_trial_poison(struct trial_lifetime *) attribute_hidden;
extern bool __gw_trial_dtor_allowed(struct trial_lifetime *) attribute_hidden;
static struct link_map *trial_dso;
static void *trial_dso_symbol;

int __gw_trial_prepare_dso(void *symbol);

int __gw_trial_prepare_dso(void *symbol) {
  if (!__gw_trial_is_owner() || !symbol) {
    return EPERM;
  }
  if (trial_dso_symbol == symbol) {
    return 0;
  }
  if (trial_dso_symbol) {
    return EBUSY;
  }

  __rtld_lock_lock_recursive(GL(dl_load_lock));
  struct link_map *map = _dl_find_dso_for_object((ElfW(Addr))symbol);
  if (map) {
    atomic_fetch_add_relaxed(&map->l_tls_dtor_count, 1);
    trial_dso_symbol = symbol;
    __atomic_store_n(&trial_dso, map, __ATOMIC_RELEASE);
  }
  __rtld_lock_unlock_recursive(GL(dl_load_lock));
  return map ? 0 : ENOENT;
}

int __gw_trial_release_dso(void);

int __gw_trial_release_dso(void) {
  if (!__gw_trial_is_owner()) {
    return EPERM;
  }
  if (__gw_trial_has_slots()) {
    return EBUSY;
  }
  if (!trial_dso) {
    return ENOENT;
  }

  struct link_map *map = trial_dso;
  __atomic_store_n(&trial_dso, NULL, __ATOMIC_RELEASE);
  trial_dso_symbol = NULL;
  atomic_fetch_add_release(&map->l_tls_dtor_count, -1);
  return 0;
}

static int trial_register_dtor(struct trial_lifetime *slot, dtor_func fn,
                               void *obj, void *symbol) {
  struct link_map *map = __atomic_load_n(&trial_dso, __ATOMIC_ACQUIRE);
  if (!__gw_trial_dtor_allowed(slot) || !map || symbol != trial_dso_symbol ||
      (uintptr_t)fn < map->l_map_start || (uintptr_t)fn >= map->l_map_end) {
    __gw_trial_poison(slot);
    return ENOTSUP;
  }

  long ptr = INTERNAL_SYSCALL_CALL(mmap, NULL, sizeof(struct dtor_list),
                                   PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (INTERNAL_SYSCALL_ERROR_P(ptr)) {
    __gw_trial_poison(slot);
    return (int)-ptr;
  }
  struct dtor_list *node = (void *)ptr;
  PTR_MANGLE(fn);
  node->func = fn;
  node->obj = obj;
  node->next = slot->dtors;
  slot->dtors = node;
  return 0;
}

void __gw_trial_tls_dtors(struct trial_lifetime *) attribute_hidden;

void __gw_trial_tls_dtors(struct trial_lifetime *slot) {
  while (slot->dtors) {
    struct dtor_list *node = slot->dtors;
    slot->dtors = node->next;
    dtor_func fn = node->func;
    PTR_DEMANGLE(fn);
    fn(node->obj);
    if (INTERNAL_SYSCALL_CALL(munmap, node, sizeof *node)) {
      __gw_trial_poison(slot);
      return;
    }
  }
}
