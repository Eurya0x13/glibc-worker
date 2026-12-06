#include "borrowed_carrier.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>

static unsigned prepared, checked;
static int generation_changed;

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

int main(void) {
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
  puts("Borrowed TLS snapshot publication PASS");
}
