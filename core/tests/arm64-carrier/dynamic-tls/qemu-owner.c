#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { MODULES = 24, STACK_BYTES = 256 * 1024 };

typedef int (*control)(uintptr_t, size_t);
typedef void *(*getter)(void);
extern uintptr_t with_test_tp(void *, uintptr_t (*)(void *), void *);

static int (*owner)(void);
static control prepare;
static uintptr_t target;

static uintptr_t try_prepare(void *arg) {
  return owner() ? -1u : (uintptr_t)prepare(target, (uintptr_t)arg);
}

struct round {
  getter desc, trad;
  volatile unsigned char *(*ld)(void);
  unsigned char before, after;
  void *record;
};

/* Access is through the actual compiled DSO. Only GNU rtld reads the trial
 * registry. This function never dereferences an unverified raw TLS pointer. */
static uintptr_t visit(void *arg) {
  struct round *r = arg;
  unsigned char *p = r->desc();
  volatile unsigned char *l = r->ld();
  if (!p || p != r->trad() || *p != r->before ||
      *l != (r->before == 17 ? 29 : r->before)) {
    return 1;
  }
  r->record = p;
  *p = r->after;
  *l = r->after;
  return *p == r->after ? 0 : 2;
}

static uintptr_t use_getter(void *arg) {
  getter call = (getter)arg;
  return (uintptr_t)call();
}

int main(int argc, char **argv) {
  int (*alloc)(void *, size_t, void **, void **, void **) =
      dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  int (*bind)(uintptr_t, void *, int) =
      dlsym(RTLD_DEFAULT, "__gw_trial_register");
  control check = dlsym(RTLD_DEFAULT, "__gw_trial_tls_check");
  prepare = dlsym(RTLD_DEFAULT, "__gw_trial_tls_prepare");
  owner = dlsym(RTLD_DEFAULT, "__gw_trial_tls_owner");
  assert(owner && owner() && alloc && bind && prepare && check);
  void *tp[3], *logical_tp[2];
  size_t capacities[2];
  for (int i = 0; i < 3; i++) {
    /* Guard the test against plain host-libc TLS access under the fake TP. */
    tp[i] = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(tp[i] != MAP_FAILED);
    if (i == 2) {
      continue;
    }
    void *space = mmap(NULL, STACK_BYTES, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *token, *logical, *top;
    assert(space != MAP_FAILED &&
           !alloc(space, STACK_BYTES, &token, &logical, &top));
    logical_tp[i] = logical;
    /* glibc AArch64: tcbhead_t starts with DTV; dtv[-1].counter is capacity. */
    void *dtv;
    memcpy(&dtv, logical, sizeof dtv);
    memcpy(&capacities[i], (char *)dtv - 2 * sizeof(uintptr_t), sizeof(size_t));
    assert(!bind((uintptr_t)tp[i], token, gettid()));
  }
  target = (uintptr_t)tp[0];
  assert(!check(target, 1) || check(target, 1) == EAGAIN);
  assert(prepare(0, 1) == ESRCH && check(target, 0) == ENOENT);
  assert(with_test_tp(tp[2], try_prepare, (void *)1) == EPERM);
  assert(with_test_tp(tp[1], try_prepare, (void *)1) == EPERM);

  void *maps[MODULES];
  size_t mod[MODULES];
  for (int i = 0; i < MODULES; i++) {
    char file[64];
    snprintf(file, sizeof file, "./module-%d.so", i);
    maps[i] = dlopen(file, RTLD_NOW | RTLD_LOCAL);
    assert(maps[i] && !dlinfo(maps[i], RTLD_DI_TLS_MODID, &mod[i]));
  }

  int n = MODULES - 1;
  size_t old_id = mod[n], second_id = 0;
  assert(old_id > capacities[0] && old_id > capacities[1]);
  for (int phase = 0; phase < 3; phase++) {
    struct round r[2] = {0};
    for (int i = 0; i < 2; i++) {
      r[i].desc = (getter)dlsym(maps[n], "descriptor_pointer");
      r[i].trad = (getter)dlsym(maps[n], "traditional_pointer");
      r[i].ld = dlsym(maps[n], "local_pointer");
      r[i].before = 17;
      r[i].after = 81 + i;
      assert(r[i].desc && r[i].trad && r[i].ld);
      assert(check((uintptr_t)tp[i], mod[n]) == EAGAIN);
      if (argc == 2 && i == 0 && phase == 0) {
        getter g = !strcmp(argv[1], "desc") ? r[i].desc : r[i].trad;
        with_test_tp(tp[i], use_getter, (void *)g);
        abort();
      }
      assert(!prepare((uintptr_t)tp[i], mod[n]));
      assert(!check((uintptr_t)tp[i], mod[n]));
      void *dtv;
      size_t capacity;
      memcpy(&dtv, logical_tp[i], sizeof dtv);
      memcpy(&capacity, (char *)dtv - 2 * sizeof(uintptr_t), sizeof capacity);
      assert(mod[n] <= capacity);
      assert(!with_test_tp(tp[i], visit, &r[i]));
      printf("phase=%d slot=%d id=%zu value=%d\n", phase, i, mod[n],
             r[i].after);
    }
    assert(r[0].record != r[1].record);
    /* Unrelated generation change must make admission fail until refreshed,
     * without clobbering the live module's prior per-carrier contents. */
    int remove = phase;
    assert(!dlclose(maps[remove]));
    maps[remove] = NULL;
    for (int i = 0; i < 2; i++) {
      assert(check((uintptr_t)tp[i], mod[n]) == EAGAIN);
      assert(!prepare((uintptr_t)tp[i], mod[n]));
      r[i].before = 81 + i;
      r[i].after = 91 + i;
      assert(!with_test_tp(tp[i], visit, &r[i]));
    }
    assert(!dlclose(maps[n]));
    maps[n] = NULL;
    assert(check(target, mod[n]) == ENOENT);
    if (phase == 1) {
      second_id = mod[n];
    }
    if (phase < 2) {
      maps[n] = dlopen("./module-23.so", RTLD_NOW | RTLD_LOCAL);
      assert(maps[n] && !dlinfo(maps[n], RTLD_DI_TLS_MODID, &mod[n]));
    }
  }
  assert(mod[n] == second_id);
  printf("QEMU PASS initial_capacity=%zu module_ids=%zu/%zu/%zu\n",
         capacities[0], old_id, second_id, mod[n]);
  return 0;
}
