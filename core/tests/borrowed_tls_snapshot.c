#define _GNU_SOURCE
#include "borrowed_carrier.h"
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned prepared, checked;
static int generation_changed;
static _Thread_local volatile int tls_control;

static int prepare(uintptr_t physical, size_t module) {
  assert(physical == 9 && module == 1 + prepared);
  prepared++;
  return 0;
}

static int check(uintptr_t physical, size_t witness) {
  assert(physical == 9 && witness == 1);
  checked++;
  return generation_changed ? EAGAIN : 0;
}

static void check_generation(void) {
  size_t ids[] = {1, 2, 3};
  const struct gw_borrowed_tls_snapshot snapshot = {
      .ids = ids, .count = 3, .prepare = prepare, .check = check};
  const struct gw_borrowed_carrier lease = {.token = (void *)1, .ticket = 1};

  assert(!gw_borrowed_tls_apply(&snapshot, &lease, 9, 0));
  assert(prepared == 3 && !checked);

  prepared = 0;
  assert(!gw_borrowed_tls_apply(&snapshot, &lease, 9, 1));
  assert(!prepared && checked == 1);

  generation_changed = 1;
  assert(!gw_borrowed_tls_apply(&snapshot, &lease, 9, 1));
  assert(prepared == 3 && checked == 2);
}

int __gw_trial_tls_prepare(uintptr_t physical, size_t module) {
  return physical == 9 && module ? 0 : EINVAL;
}

static void check_collection(void) {
  tls_control = 1;
  void *image = dlopen(NULL, RTLD_NOW);
  size_t id = 0;
  assert(image && !dlinfo(image, RTLD_DI_TLS_MODID, &id) && id);

  struct gw_borrowed_tls_snapshot snapshot = {0};
  assert(!gw_borrowed_tls_collect(&snapshot));
  assert(snapshot.prepare == __gw_trial_tls_prepare);
  assert(snapshot.count > 0 && snapshot.capacity >= snapshot.count);
  int included = 0;
  for (size_t index = 0; index < snapshot.count; ++index) {
    included |= snapshot.ids[index] == id;
  }
  assert(included);

  size_t *allocation = snapshot.ids;
  assert(!gw_borrowed_tls_collect(&snapshot) && snapshot.ids == allocation);
  const struct gw_borrowed_carrier lease = {.token = (void *)1, .ticket = 1};
  assert(!gw_borrowed_tls_apply(&snapshot, &lease, 9, 0));
  assert(!gw_borrowed_carrier_refresh(&lease, 9));
  gw_borrowed_tls_dispose(&snapshot);
  assert(!snapshot.ids && !snapshot.count && !snapshot.capacity);
  assert(!dlclose(image));
}

static unsigned reap_count;

static int reap(void *token, uint64_t ticket) {
  assert(token == (void *)1 && ticket == 1);
  return reap_count++ == 0 ? EBUSY : 0;
}

static void check_release_retry(void) {
  struct gw_borrowed_carrier lease = {
      .token = (void *)1, .ticket = 1, .reap = reap};
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  lease.storage = mmap(NULL, page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(lease.storage != MAP_FAILED);

  assert(gw_borrowed_carrier_release(&lease) == EBUSY);
  assert(lease.storage && lease.token);
  assert(gw_borrowed_carrier_release(&lease) == EINVAL);
  assert(lease.storage && !lease.token);

  lease.size = page;
  assert(!gw_borrowed_carrier_release(&lease));
  assert(!lease.storage && !lease.ticket && reap_count == 2);
}

int main(void) {
  check_generation();
  check_collection();
  check_release_retry();
  puts("Borrowed TLS snapshot publication PASS");
}
