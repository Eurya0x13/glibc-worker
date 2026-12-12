/* Production loader, plain C transport. No VM or second libc is simulated. */
#define _GNU_SOURCE
#include "dlopen_backend.h"
#include "internal/dlopen_scope_plan.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const struct gw_dlopen_api_v1 *api;
static unsigned checks;
static _Atomic unsigned closes;
static uint64_t enter_during_probe;
static int reject_close;
static const _Atomic uint8_t *quarantined;
static unsigned planned;

#define CHECK(expression)                                         \
  do {                                                            \
    checks++;                                                     \
    if (!(expression)) {                                          \
      fprintf(stderr, "Scope check failed at %d: %s\n", __LINE__, \
              #expression);                                       \
      abort();                                                    \
    }                                                             \
  } while (0)

static int resolve(void *ctx, const char *path, char image[GW_LOADER_PATH],
                   struct gw_loader_error *error, void *unused) {
  (void)ctx;
  (void)error;
  (void)unused;

  snprintf(image, GW_LOADER_PATH, "%s", path);
  return GW_OK;
}

static int load(void *ctx, uint64_t id, const char *image, int32_t *metadata,
                struct gw_loader_error *error) {
  (void)ctx;
  (void)image;
  (void)error;

  /* Before publication the loader grants entry only to the initializer.
     A prepared plan must leave that decision to the general path. */
  struct gw_dlopen_scope_plan plan;
  gw_dlopen_prepare_scope(id, &plan);
  void *cache = NULL;
  CHECK(gw_dlopen_scope_enter_cached(id, &cache));
  CHECK(!gw_dlopen_try_scope(&plan, cache, quarantined));
  CHECK(gw_dlopen_scope_leave_cached(id, cache));
  *metadata = 71;
  return GW_OK;
}

static int close_image(void *ctx, uint64_t id, struct gw_loader_error *error) {
  (void)ctx;
  (void)id;

  closes++;
  return reject_close
             ? gw_dlopen_fail(error, GW_E_LOAD, "controlled close refusal")
             : GW_OK;
}

static uint64_t current(void *ctx) {
  if (enter_during_probe) {
    uint64_t id = enter_during_probe;
    enter_during_probe = 0;
    if (!gw_dlopen_scope_enter(id)) {
      abort();
    }
  }

  return ctx ? *(uint64_t *)ctx : 0;
}

static int find(void *ctx, uint64_t id, const char *name, const char *sig,
                void **entry, struct gw_loader_error *error) {
  (void)ctx;
  (void)name;
  (void)sig;
  (void)entry;

  unsigned before = closes;
  if (api->close(NULL, id, error) != GW_ERROR || error->code != GW_E_BUSY ||
      api->module_state(id) != GW_MODULE_LIVE || closes != before) {
    abort();
  }

  return GW_NOT_FOUND;
}

static void busy(uint64_t target, uint64_t innermost) {
  struct gw_loader_error error;
  unsigned before = closes;

  CHECK(api->close(&innermost, target, &error) == GW_ERROR);
  CHECK(error.code == GW_E_BUSY && api->module_state(target) == GW_MODULE_LIVE);
  CHECK(closes == before && !gw_dlopen_is_quarantined());
}

static void nested(uint64_t a, uint64_t b) {
  CHECK(gw_dlopen_scope_enter(a));
  busy(a, a); /* Direct self close. */
  CHECK(gw_dlopen_scope_enter(b));
  busy(a, b); /* A -> B -> close(A). */
  CHECK(gw_dlopen_scope_enter(a));
  busy(a, b); /* Repeated occurrence of A. */
  CHECK(!gw_dlopen_scope_leave(42));
  CHECK(gw_dlopen_scope_leave(a));
  busy(a, b); /* Outer A remains protected. */
  CHECK(gw_dlopen_scope_leave(b));
  CHECK(!gw_dlopen_scope_leave(b));
  busy(a, 0);

  /* A general leave must not consume an executing scope. */
  gw_dlopen_leave(a);
  busy(a, 0);
  CHECK(gw_dlopen_scope_leave(a));
  CHECK(!gw_dlopen_scope_leave(a));
  CHECK(!gw_dlopen_scope_leave(42));

  /* Repetition has no independent 12/512-depth storage ceiling. */
  for (unsigned i = 0; i < 1024; i++) {
    CHECK(gw_dlopen_scope_enter(a));
  }
  for (unsigned i = 0; i < 1023; i++) {
    CHECK(gw_dlopen_scope_leave(a));
  }
  busy(a, 0);
  CHECK(gw_dlopen_scope_leave(a));
}

struct closing {
  uint64_t id;
  _Atomic int done, foreign_leave;
  int result;
};

static void *closer(void *opaque) {
  struct closing *test = opaque;
  struct gw_loader_error error;

  atomic_store(&test->foreign_leave, gw_dlopen_scope_leave(test->id));
  test->result = api->close(NULL, test->id, &error);
  atomic_store(&test->done, 1);
  return NULL;
}

static void planned_scopes(uint64_t id, void *cache) {
  struct gw_dlopen_scope_plan plan;
  gw_dlopen_prepare_scope(0, &plan);
  CHECK(!plan.lifetime && !gw_dlopen_try_scope(&plan, cache, quarantined));
  gw_dlopen_prepare_scope(id, &plan);
  CHECK(!gw_dlopen_try_scope(&plan, NULL, quarantined));
  CHECK(!gw_dlopen_try_scope(&plan, cache, NULL));
  if (!plan.lifetime) return; /* Kernel has no expedited writer barrier. */

  planned++;
  _Atomic uint8_t blocked = 1;
  CHECK(!gw_dlopen_try_scope(&plan, cache, &blocked));
  _Atomic uint64_t *outer = gw_dlopen_try_scope(&plan, cache, quarantined);
  CHECK(outer && !gw_dlopen_try_scope(&plan, cache, &blocked));
  CHECK(gw_dlopen_scope_enter_cached(id, &cache));
  _Atomic uint64_t *inner = gw_dlopen_try_scope(&plan, cache, quarantined);
  CHECK(outer == inner);
  gw_dlopen_end_scope(&plan, inner);
  CHECK(gw_dlopen_scope_leave(id));
  busy(id, 0);
  gw_dlopen_end_scope(&plan, outer);
  CHECK(!gw_dlopen_scope_leave_cached(id, cache));

  CHECK(gw_dlopen_scope_enter(id));
  inner = gw_dlopen_try_scope(&plan, cache, quarantined);
  CHECK(inner == outer);
  gw_dlopen_end_scope(&plan, inner);
  busy(id, 0);
  CHECK(gw_dlopen_scope_leave(id));
}

static void cross_thread(uint64_t id, void **cache,
                         const struct gw_dlopen_scope_plan *plan) {
  unsigned before = closes;
  _Atomic uint64_t *lease = NULL;
  if (plan && plan->lifetime) {
    lease = gw_dlopen_try_scope(plan, *cache, quarantined);
    CHECK(lease);
  } else {
    CHECK(gw_dlopen_scope_enter_cached(id, cache));
  }
  CHECK(gw_dlopen_enter(id));
  struct closing test = {.id = id, .foreign_leave = -1};
  pthread_t thread;
  CHECK(!pthread_create(&thread, NULL, closer, &test));

  while (api->module_state(id) != GW_MODULE_CLOSING) {
    sched_yield();
  }

  CHECK(!atomic_load(&test.foreign_leave) && !atomic_load(&test.done));
  CHECK(!gw_dlopen_scope_enter(id) && !gw_dlopen_enter(id));
  CHECK(!gw_dlopen_scope_enter_cached(id, cache));
  if (plan) CHECK(!gw_dlopen_try_scope(plan, *cache, quarantined));
  struct gw_loader_error error;
  void *entry = (void *)(uintptr_t)1;
  CHECK(api->find(NULL, id, "scope", NULL, &entry, &error) == GW_ERROR &&
        error.code == GW_E_HANDLE && !entry);

  gw_dlopen_leave(id);
  gw_dlopen_leave(id); /* No general pin remains to match this release. */
  CHECK(api->module_state(id) == GW_MODULE_CLOSING && closes == before &&
        !atomic_load(&test.done));

  if (lease) {
    gw_dlopen_end_scope(plan, lease);
  } else {
    CHECK(gw_dlopen_scope_leave_cached(id, *cache));
  }
  CHECK(!pthread_join(thread, NULL));
  CHECK(test.result == GW_OK && atomic_load(&test.done) &&
        closes == before + 1);
  CHECK(!gw_dlopen_scope_leave(id) && api->module_state(id) == GW_MODULE_STALE);
  CHECK(api->close(NULL, id, &error) == GW_ERROR && error.code == GW_E_HANDLE &&
        closes == before + 1);
}

static void *unpin(void *opaque) {
  uint64_t id = *(uint64_t *)opaque;

  while (api->module_state(id) != GW_MODULE_CLOSING) {
    sched_yield();
  }

  gw_dlopen_leave(id);
  return NULL;
}

static void transferable(uint64_t id) {
  CHECK(gw_dlopen_enter(id));
  CHECK(!gw_dlopen_scope_leave(id)); /* Cannot consume a general pin either. */

  pthread_t thread;
  CHECK(!pthread_create(&thread, NULL, unpin, &id));

  struct gw_loader_error error;
  CHECK(api->close(NULL, id, &error) == GW_OK);
  CHECK(!pthread_join(thread, NULL));
}

int main(void) {
  api = gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api);
  CHECK(api);
  struct gw_dlopen_config config = {
      .transport = {load, close_image, find, current},
      .resolve_image = resolve};
  struct gw_loader_error error;
  CHECK(gw_dlopen_configure(&config, &error) == GW_OK);
  CHECK(gw_dlopen_activate(&error) == GW_OK);
  quarantined = (const _Atomic uint8_t *)gw_dlopen_quarantined_ptr();
  CHECK(quarantined);

  const char *temp = getenv("TMPDIR");
  char directory[256];
  int length = snprintf(directory, sizeof directory, "%s/gw-scopes-XXXXXX",
                        temp && temp[0] ? temp : ".");
  CHECK(length > 0 && (size_t)length < sizeof directory);
  CHECK(mkdtemp(directory));
  char paths[FB_MODULES][sizeof directory + 16];
  struct gw_dlopen_library modules[FB_MODULES];
  for (unsigned i = 0; i < FB_MODULES; i++) {
    snprintf(paths[i], sizeof paths[i], "%s/%u", directory, i);
    FILE *file = fopen(paths[i], "w");
    CHECK(file && !fclose(file));
    CHECK(api->open(NULL, paths[i], GW_OPEN_GUEST, &modules[i], &error) ==
          GW_OK);
    CHECK(gw_dlopen_scope_enter(modules[i].handle));
  }

  busy(modules[0].handle, modules[63].handle);
  for (unsigned i = 0; i < FB_MODULES; i++) {
    CHECK(gw_dlopen_scope_leave(modules[i].handle));
  }

  uint64_t a = modules[0].handle, b = modules[1].handle;
  nested(a, b);

  void *entry = NULL;
  CHECK(api->find(NULL, a, "scope", NULL, &entry, &error) == GW_NOT_FOUND);
  CHECK(!gw_dlopen_scope_leave(a)); /* find's automatic scope was released. */

  enter_during_probe = a;
  busy(a, b); /* Recheck after the transport probe. */
  CHECK(gw_dlopen_scope_leave(a));

  reject_close = 1;
  CHECK(api->close(NULL, a, &error) == GW_ERROR && error.code == GW_E_LOAD);
  CHECK(api->module_state(a) == GW_MODULE_LIVE);
  reject_close = 0;
  CHECK(gw_dlopen_enter(a) && gw_dlopen_scope_enter(a));
  CHECK(gw_dlopen_scope_leave(a));
  gw_dlopen_leave(a);

  /* JNI reuses this thread node across providers and module generations.
     Cached and ordinary calls must share the same scope depth. */
  void *cache = NULL;
  CHECK(gw_dlopen_scope_enter_cached(a, &cache) && cache);
  CHECK(gw_dlopen_scope_enter_cached(b, &cache));
  CHECK(gw_dlopen_scope_enter(a));
  CHECK(gw_dlopen_scope_leave_cached(a, cache));
  busy(a, b);
  CHECK(gw_dlopen_scope_leave(b));
  CHECK(gw_dlopen_scope_leave_cached(a, cache));
  CHECK(!gw_dlopen_scope_leave_cached(a, cache));

  for (unsigned i = 0; i < FB_MODULES; i++) {
    planned_scopes(modules[i].handle, cache);
  }
  CHECK(planned == 0 || planned == FB_MODULES);
  cross_thread(modules[2].handle, &cache, NULL);
  CHECK(api->open(NULL, paths[2], GW_OPEN_GUEST, &modules[2], &error) == GW_OK);

  struct gw_dlopen_scope_plan stale;
  gw_dlopen_prepare_scope(a, &stale);
  cross_thread(a, &cache, &stale);
  CHECK(!gw_dlopen_try_scope(&stale, cache, quarantined));

  CHECK(api->open(NULL, paths[0], GW_OPEN_GUEST, &modules[0], &error) == GW_OK);
  uint64_t reused = modules[0].handle;
  CHECK(reused != a && fb_module_index(reused) == fb_module_index(a));
  CHECK(api->module_state(a) == GW_MODULE_STALE);
  CHECK(!gw_dlopen_try_scope(&stale, cache, quarantined));
  planned_scopes(reused, cache);
  CHECK(!gw_dlopen_scope_enter(a) && !gw_dlopen_enter(a));
  CHECK(!gw_dlopen_scope_enter_cached(a, &cache));
  CHECK(gw_dlopen_scope_enter_cached(reused, &cache) &&
        gw_dlopen_enter(reused));
  CHECK(!gw_dlopen_try_scope(&stale, cache, quarantined));
  CHECK(!gw_dlopen_scope_enter_cached(a, &cache));
  CHECK(!gw_dlopen_scope_leave_cached(a, cache));

  CHECK(!gw_dlopen_scope_leave(a));
  gw_dlopen_leave(a);
  busy(reused, 0);
  CHECK(gw_dlopen_scope_leave(reused));

  CHECK(gw_dlopen_scope_enter(b));
  busy(reused, 0); /* The stale release must have left the new pin intact. */
  CHECK(gw_dlopen_scope_leave(b));
  gw_dlopen_leave(reused);
  transferable(b);

  for (unsigned i = 0; i < FB_MODULES; i++) {
    if (i != 1) {
      CHECK(api->close(NULL, modules[i].handle, &error) == GW_OK);
    }
    CHECK(!unlink(paths[i]));
  }
  CHECK(!rmdir(directory));
  CHECK(gw_dlopen_stop(&error) == GW_OK);

  printf(
      "{\"result\":\"PASS\",\"checks\":%u,\"ancestor_close\":true,"
      "\"recursive_scopes\":true,\"thread_affinity\":true,"
      "\"transferable_pins\":true,\"mixed_borrows\":true,"
      "\"generation_reuse\":true,\"cross_thread_close\":true,"
      "\"prepared_scopes\":%u}\n",
      checks, planned);
}
