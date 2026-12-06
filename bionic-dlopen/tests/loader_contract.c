#include "dlopen_backend.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Test the Host policy with an ordinary C adapter. This deliberately does not
 * claim to start a second libc; the JNI integration tests cover that runtime.
 */
static const struct gw_dlopen_api_v1 *api;
static int resolves, opens, closes, fail_next, fail_resolve;
static uint64_t failed_id;

static void temp_path(char *path, size_t capacity, const char *stem) {
  const char *temp = getenv("TMPDIR");
  int length =
      snprintf(path, capacity, "%s/%s", temp && temp[0] ? temp : ".", stem);
  assert(length > 0 && (size_t)length < capacity);
}

static void *probe_initialization(void *context) {
  uint64_t id = *(uint64_t *)context;
  struct gw_loader_error error;
  void *entry = (void *)(uintptr_t)1;

  assert(!gw_dlopen_enter(id) && !gw_dlopen_scope_enter(id));
  assert(!gw_dlopen_scope_leave(id));
  gw_dlopen_leave(id);
  assert(api->find(NULL, id, "answer", NULL, &entry, &error) == GW_ERROR &&
         error.code == GW_E_HANDLE && !entry);
  assert(api->close(NULL, id, &error) == GW_ERROR &&
         error.code == GW_E_HANDLE &&
         api->module_state(id) == GW_MODULE_LOADING);
  assert(gw_dlopen_begin_load_rollback(id, &error) == GW_ERROR &&
         error.code == GW_E_HANDLE);
  return NULL;
}

static int answer(int value) {
  return value + 7;
}

static int resolve(void *context, const char *path, char image[GW_LOADER_PATH],
                   struct gw_loader_error *error, void *unused) {
  (void)context;
  (void)unused;

  resolves++;
  if (fail_resolve) {
    /* No slot exists yet. The resolver still owns this operation and can
       call back into the loader while stop refuses to release its wiring. */
    struct gw_loader_error stop_error;
    assert(!gw_dlopen_last_handle());
    assert(gw_dlopen_stop(&stop_error) == GW_ERROR &&
           stop_error.code == GW_E_BUSY);
    return gw_dlopen_fail(error, GW_E_IMAGE, "controlled resolver failure");
  }

  snprintf(image, GW_LOADER_PATH, "%s", path);
  return GW_OK;
}

static int load(void *context, uint64_t id, const char *image,
                int32_t *metadata, struct gw_loader_error *error) {
  (void)context;
  (void)image;
  opens++;

  if (fail_next) {
    fail_next = 0;
    failed_id = id;
    assert(api->module_state(id) == GW_MODULE_LOADING);
    assert(!gw_dlopen_enter(id) && gw_dlopen_scope_enter(id));

    pthread_t thread;
    assert(!pthread_create(&thread, NULL, probe_initialization, &id));
    assert(!pthread_join(thread, NULL));

    void *entry = NULL;
    assert(api->find(NULL, id, "answer", NULL, &entry, error) == GW_OK &&
           ((int (*)(int))entry)(35) == 42);
    assert(gw_dlopen_scope_leave(id));
    assert(gw_dlopen_begin_load_rollback(id, error) == GW_OK);
    assert(!gw_dlopen_scope_enter(id) && !gw_dlopen_enter(id));
    return gw_dlopen_fail(error, GW_E_LOAD, "controlled C adapter failure");
  }

  *metadata = 71; /* An opaque C result, not a JNI version. */
  return GW_OK;
}

static int close_image(void *context, uint64_t id,
                       struct gw_loader_error *error) {
  (void)context;
  (void)id;
  (void)error;

  closes++;
  return GW_OK;
}

static int find(void *context, uint64_t id, const char *name,
                const char *binding, void **entry,
                struct gw_loader_error *error) {
  (void)context;
  (void)id;
  (void)binding;
  (void)error;

  if (strcmp(name, "answer")) {
    return GW_NOT_FOUND;
  }

  *entry = (void *)answer;
  return GW_OK;
}

static uint64_t current_module(void *context) {
  return context ? *(uint64_t *)context : 0;
}

static void module_capacity(void) {
  _Static_assert(FB_MODULES == 64, "reviewed module capacity");
  char directory[256];
  temp_path(directory, sizeof directory, "gw-module-capacity-XXXXXX");
  assert(mkdtemp(directory));
  char paths[FB_MODULES + 1][sizeof directory + 16];
  struct gw_dlopen_library libraries[FB_MODULES], extra;
  struct gw_loader_error error;

  for (size_t i = 0; i <= FB_MODULES; i++) {
    snprintf(paths[i], sizeof paths[i], "%s/%zu", directory, i);
    FILE *file = fopen(paths[i], "w");
    assert(file && !fclose(file));
    if (i < FB_MODULES) {
      assert(api->open(NULL, paths[i], GW_OPEN_GUEST, &libraries[i], &error) ==
             GW_OK);
      assert(fb_module_index(libraries[i].handle) == (int)i);
    }
  }

  int before = opens;
  assert(api->open(NULL, paths[FB_MODULES], GW_OPEN_GUEST, &extra, &error) ==
         GW_ERROR);
  assert(!extra.handle && error.code == GW_E_CAPACITY && opens == before);

  void *entry = NULL;
  assert(api->find(NULL, libraries[63].handle, "answer", NULL, &entry,
                   &error) == GW_OK &&
         ((int (*)(int))entry)(35) == 42);

  uint64_t retired = libraries[32].handle;
  assert(api->close(NULL, retired, &error) == GW_OK);
  assert(api->open(NULL, paths[FB_MODULES], GW_OPEN_GUEST, &libraries[32],
                   &error) == GW_OK);
  assert(libraries[32].handle != retired &&
         fb_module_index(libraries[32].handle) == 32);
  assert(api->owns_handle(retired) &&
         api->module_state(retired) == GW_MODULE_STALE);

  for (size_t i = 0; i < FB_MODULES; i++) {
    assert(api->close(NULL, libraries[i].handle, &error) == GW_OK);
  }
  for (size_t i = 0; i <= FB_MODULES; i++) {
    assert(!unlink(paths[i]));
  }
  assert(!rmdir(directory));
}

static void check_route(const char *path, uint32_t flags, int expected) {
  struct gw_dlopen_library library = {0};
  struct gw_loader_error error = {0};
  int before = opens;
  assert(api->open(NULL, path, flags, &library, &error) == expected);
  assert(error.code == GW_E_NONE);

  if (expected == GW_PASS) {
    assert(!library.handle && !library.metadata);
    assert(resolves == before && opens == before && closes == before);
    return;
  }

  assert(resolves == before + 1 && opens == before + 1);
  assert(api->owns_handle(library.handle) && library.metadata == 71);
  assert(api->close(NULL, library.handle, &error) == GW_OK);
  assert(closes == opens);
}

int main(int argc, char **argv) {
  api = gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api);
  assert(api && !gw_dlopen_query(99, sizeof *api));
  assert(!gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api + 1));
  struct gw_loader_error error = {0};
  struct gw_dlopen_library lib = {0}, duplicate = {0};
  struct gw_dlopen_config config = {
      .transport = {load, close_image, find, current_module},
      .resolve_image = resolve};
  assert(!gw_dlopen_last_handle());
  assert(gw_dlopen_activate(&error) == GW_ERROR &&
         error.code == GW_E_NOT_READY);
  assert(gw_dlopen_stop(&error) == GW_ERROR && error.code == GW_E_NOT_READY);
  assert(gw_dlopen_configure(&config, &error) == GW_OK);
  assert(gw_dlopen_configure(&config, &error) == GW_ERROR &&
         error.code == GW_E_BUSY);

  if (argc != 1) {
    assert(argc == 4);
    int gnu = !strcmp(argv[1], "gnu");
    assert(gnu || !strcmp(argv[1], "bionic"));
    assert(gw_dlopen_activate(&error) == GW_OK);

    check_route(argv[2], GW_OPEN_AUTO, GW_PASS);
    check_route(argv[3], GW_OPEN_AUTO, gnu ? GW_OK : GW_PASS);
    if (gnu) {
      check_route(argv[2], GW_OPEN_GUEST, GW_OK);
    }
    assert(gw_dlopen_stop(&error) == GW_OK);
    return 0;
  }

  char path[256];
  temp_path(path, sizeof path, "gw-loader-contract-XXXXXX");
  int fd = mkstemp(path);
  assert(fd >= 0);
  close(fd);

  assert(api->open(NULL, path, GW_OPEN_GUEST, &lib, &error) == GW_ERROR);
  assert(error.code == GW_E_NOT_READY);
  assert(gw_dlopen_activate(&error) == GW_OK);
  assert(api->open(NULL, path, GW_OPEN_AUTO, &lib, &error) == GW_ERROR);
  assert(error.code == GW_E_IMAGE && !lib.handle && opens == 0);
  fail_resolve = 1;
  assert(api->open(NULL, path, GW_OPEN_GUEST, &lib, &error) == GW_ERROR);
  assert(error.code == GW_E_IMAGE && !lib.handle && opens == 0);
  fail_resolve = 0;

  assert(api->open(NULL, path, GW_OPEN_GUEST, &lib, &error) == GW_OK);
  assert(lib.metadata == 71 && api->owns_handle(lib.handle));
  assert(gw_dlopen_last_handle() == lib.handle);
  assert(api->open(NULL, path, GW_OPEN_GUEST, &duplicate, &error) == GW_ERROR);
  assert(error.code == GW_E_DUPLICATE && gw_dlopen_last_handle() == lib.handle);

  void *entry = NULL;
  assert(api->find(NULL, lib.handle, "answer", NULL, &entry, &error) == GW_OK);
  assert(((int (*)(int))entry)(35) == 42);
  assert(api->find(NULL, lib.handle, "absent", NULL, &entry, &error) ==
         GW_NOT_FOUND);
  assert(!entry);

  assert(gw_dlopen_stop(&error) == GW_ERROR && error.code == GW_E_BUSY);
  assert(api->close(&lib.handle, lib.handle, &error) == GW_ERROR);
  assert(error.code == GW_E_BUSY);

  uint64_t old = lib.handle;
  assert(api->close(NULL, old, &error) == GW_OK);
  assert(api->owns_handle(old) && api->module_state(old) == GW_MODULE_STALE);
  assert(gw_dlopen_last_handle() == old);

  fail_next = 1;
  assert(api->open(NULL, path, GW_OPEN_GUEST, &lib, &error) == GW_ERROR);
  assert(!lib.handle && error.code == GW_E_LOAD &&
         gw_dlopen_last_handle() == old);
  assert(api->module_state(failed_id) == GW_MODULE_STALE);
  assert(api->open(NULL, path, GW_OPEN_GUEST, &lib, &error) == GW_OK);
  assert(lib.handle != old && lib.handle != failed_id);
  assert(gw_dlopen_last_handle() == lib.handle);
  assert(!gw_dlopen_scope_enter(failed_id) &&
         gw_dlopen_scope_enter(lib.handle));
  assert(gw_dlopen_scope_leave(lib.handle));
  assert(api->find(NULL, old, "answer", NULL, &entry, &error) == GW_ERROR);
  assert(error.code == GW_E_HANDLE);
  assert(api->close(NULL, lib.handle, &error) == GW_OK);
  assert(opens == 3 && closes == 2);

  module_capacity();
  uint64_t last = gw_dlopen_last_handle();
  assert(last && api->module_state(last) == GW_MODULE_STALE);
  assert(gw_dlopen_stop(&error) == GW_OK);
  assert(gw_dlopen_last_handle() == last);
  assert(gw_dlopen_activate(&error) == GW_ERROR &&
         error.code == GW_E_NOT_READY);
  assert(gw_dlopen_configure(&config, &error) == GW_ERROR &&
         error.code == GW_E_BUSY);
  assert(api->close(NULL, 42, &error) == GW_PASS);
  unlink(path);
  puts("DLOPEN_C_CONTRACT result=PASS jni_required=0 opaque_metadata=71");
  return 0;
}
