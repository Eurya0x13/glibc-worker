#include "loader_backend_internal.h"
#include "dlopen_backend.h"
#include "jni_capabilities.h"
#include "jni_layout.h"
#include "module_id.h"
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#ifdef GW_DOMAIN_JNI
#include "domain_runtime.h"
#include "host_internal.h"
#include "retirement.h"
#endif

static struct gw_loader_config config;

/* Each synchronous open has its own pending descriptor, including recursive
   JNI_OnLoad calls. Keep live descriptor names unique until Guest dlclose:
   glibc can match a previously opened object by its literal path. The module
   registry serializes ownership of each slot through load and retirement. */
static _Thread_local int *pending_image;
static int image_fds[FB_MODULES]; /* fd + 1, zero means installed image */

int gw_loader_pin_image(int fd) {
  if (!pending_image || *pending_image >= 0 || fd < 0) {
    return 0;
  }
  *pending_image = fd;
  return 1;
}

#ifdef GW_DOMAIN_JNI
_Static_assert(GW_OK == 1 && GW_RETIREMENT_QUEUED == 0 &&
                   GW_RETIREMENT_REJECTED == 1 && GW_RETIREMENT_STOPPED == 2 &&
                   GW_RETIREMENT_START_FAILED == 3,
               "Zig retirement ABI");

int gw_loader_on_retirement_thread(void) {
  return gw_retirement_is_worker();
}

static void *retire_images(void *unused) {
  (void)unused;
  gw_retirement_mark_worker();
  JavaVMAttachArgs args = {.version = JNI_VERSION_1_6,
                           .name = "glibc-worker-unload"};
  JNIEnv *env = NULL;
  if ((*gw_host_vm)->AttachCurrentThreadAsDaemon(gw_host_vm, &env, &args) !=
      JNI_OK) {
    gw_dlopen_quarantine();
    return NULL;
  }

  for (;;) {
    struct gw_loader_error error = {0};
    int rc = gw_dlopen_wait_close(env, &error);
    if (rc == GW_PASS) {
      break;
    }
    if (rc != GW_OK) {
      fprintf(stderr, "Deferred Guest unload failed: %s\n", error.message);
      gw_dlopen_quarantine();
      break;
    }
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionDescribe(env);
      (*env)->ExceptionClear(env);
    }
  }

  if ((*gw_host_vm)->DetachCurrentThread(gw_host_vm) != JNI_OK) {
    gw_dlopen_quarantine();
  }
  return NULL;
}

static int enqueue_retirement(uint64_t id, struct gw_loader_error *error) {
  int queued;
  switch (gw_retirement_enqueue(id, error, gw_dlopen_defer_close, retire_images,
                                &queued)) {
    case GW_RETIREMENT_QUEUED:
    case GW_RETIREMENT_REJECTED:
      return queued;
    case GW_RETIREMENT_STOPPED:
      return gw_loader_fail(error, GW_E_NOT_READY, "Guest loader stopped");
    case GW_RETIREMENT_START_FAILED:
      gw_dlopen_quarantine();
      return gw_loader_fail(error, GW_E_QUARANTINED,
                            "Cannot schedule Guest unload; discard process");
  }
  __builtin_unreachable();
}
#endif

int gw_loader_fail(struct gw_loader_error *error, int code, const char *text) {
  return gw_dlopen_fail(error, code, text);
}

int gw_loader_version_supported(jint v) {
  return gw_jni_accepts(GW_JNI_MAX_VERSION, v);
}

static int load(void *context, uint64_t id, const char *path, int32_t *metadata,
                struct gw_loader_error *error) {
  jint version = config.transport.load(context, id, path, error);
  *metadata = version;
  if (!gw_loader_version_supported(version)) {
    return GW_ERROR;
  }
  if (pending_image && *pending_image >= 0) {
    image_fds[fb_module_index(id)] = *pending_image + 1;
    *pending_image = -1;
  }
  return GW_OK;
}

static int close_image(void *context, uint64_t id,
                       struct gw_loader_error *error) {
  int rc = config.transport.close(context, id, error);
  if (rc == GW_OK) {
    int *slot = &image_fds[fb_module_index(id)];
    if (*slot) {
      close(*slot - 1);
      *slot = 0;
    }
  }
  return rc;
}

static int find(void *context, uint64_t id, const char *symbol,
                const char *binding, void **entry,
                struct gw_loader_error *error) {
  return config.transport.find(context, id, symbol, binding, entry, error);
}

static uint64_t current_module(void *context) {
  return config.transport.current_module(context);
}

static int resolve_image(void *context, const char *path,
                         char image[GW_LOADER_PATH],
                         struct gw_loader_error *error, void *unused) {
  (void)unused;
  return config.resolve_image(context, path, image, error,
                              config.image_context);
}

static void observe(int event, uint64_t id, int32_t metadata, void *unused) {
  (void)id;
  (void)metadata;
  (void)unused;
  struct full_bridge *counters = config.counters;

  if (event == GW_DLOPEN_OPENED) {
    int active = atomic_fetch_add(&counters->active_modules, 1) + 1;
    int peak = atomic_load(&counters->peak_modules);
    while (peak < active && !atomic_compare_exchange_weak(
                                &counters->peak_modules, &peak, active)) {
    }
  } else if (event == GW_DLOPEN_CLOSED) {
    atomic_fetch_sub(&counters->active_modules, 1);
    atomic_fetch_add(&counters->unloads, 1);
  } else {
    atomic_fetch_add(&counters->failed_loads, 1);
  }
}

int gw_loader_configure(const struct gw_loader_config *value,
                        struct gw_loader_error *error) {
  if (!value || !value->counters || !value->resolve_image ||
      !value->transport.load || !value->transport.find ||
      !value->transport.close || !value->transport.current_module) {
    return gw_loader_fail(error, GW_E_ARGUMENT,
                          "Incomplete JNI loader configuration");
  }

  struct gw_dlopen_config base = {
      .transport = {.load = load,
                    .close = close_image,
                    .find = find,
                    .current_module = current_module},
      .resolve_image = resolve_image,
      .observe = observe};

  int rc = gw_dlopen_configure(&base, error);
  if (rc == GW_OK) {
    config = *value;
  }
  return rc;
}

int gw_loader_activate(struct gw_loader_error *error) {
  return gw_dlopen_activate(error);
}

int gw_loader_stop(struct gw_loader_error *error) {
  int rc = gw_dlopen_stop(error);
#ifdef GW_DOMAIN_JNI
  if (rc == GW_OK && gw_retirement_stop()) {
    gw_dlopen_quarantine();
    return gw_loader_fail(error, GW_E_QUARANTINED,
                          "Cannot join Guest unload thread; discard process");
  }
#endif
  return rc;
}

int gw_loader_enter(uint64_t id) {
  return gw_dlopen_enter(id);
}

void gw_loader_leave(uint64_t id) {
  gw_dlopen_leave(id);
}

int gw_loader_scope_enter(uint64_t id) {
  return gw_dlopen_scope_enter(id);
}

int gw_loader_scope_leave(uint64_t id) {
  return gw_dlopen_scope_leave(id);
}

int gw_loader_scope_enter_cached(uint64_t id, void **node_cache) {
  return gw_dlopen_scope_enter_cached(id, node_cache);
}

int gw_loader_scope_leave_cached(uint64_t id, void *node) {
  return gw_dlopen_scope_leave_cached(id, node);
}

uint64_t gw_loader_last_handle(void) {
  return gw_dlopen_last_handle();
}

static const struct gw_dlopen_api_v1 *base_api(void) {
  return gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof(struct gw_dlopen_api_v1));
}

static int open_image(JNIEnv *env, const char *path, uint32_t flags,
                      struct gw_loader_library *out,
                      struct gw_loader_error *error) {
  if (out) {
    memset(out, 0, sizeof *out);
  }
  if (!env || !out) {
    return gw_loader_fail(error, GW_E_ARGUMENT,
                          "JNI environment and output required");
  }

  struct gw_dlopen_library library = {0};
  int fd = -1;
  int *outer = pending_image;
  pending_image = &fd;
  int rc = base_api()->open(env, path, flags, &library, error);
  pending_image = outer;
  if (fd >= 0) {
    close(fd); /* Duplicate, failed reservation, or rejected load. */
  }
  out->handle = library.handle;
  out->jni_version = library.metadata;
  return rc;
}

static int find_entry(JNIEnv *env, uint64_t id, const char *symbol,
                      const char *descriptor, void **entry,
                      struct gw_loader_error *error) {
  if (entry) {
    *entry = NULL;
  }
  if (base_api()->owns_handle(id)) {
    struct gw_jni_plan plan;
    int status = env ? gw_jni_parse(descriptor, &plan) : GW_JNI_INVALID;
    if (status == GW_JNI_CAPACITY) {
      return gw_loader_fail(error, GW_E_CAPACITY,
                            "Guest JNI descriptor exceeds VM limits");
    }
    if (status != GW_JNI_VALID) {
      return gw_loader_fail(error, GW_E_ARGUMENT,
                            "Explicit, valid JNI method descriptor required");
    }
  }

  return base_api()->find(env, id, symbol, descriptor, entry, error);
}

static int close_library(JNIEnv *env, uint64_t id,
                         struct gw_loader_error *error) {
  if (base_api()->owns_handle(id) && !env) {
    return gw_loader_fail(error, GW_E_ARGUMENT, "JNI environment required");
  }

  int rc = base_api()->close(env, id, error);
  if (rc == GW_OK) {
    printf("LOAD_PROXY operation=unload target=glibc handle=%llx unloads=%d\n",
           (unsigned long long)id, atomic_load(&config.counters->unloads));
  }
  return rc;
}

static int owns_handle(uint64_t id) {
  return base_api()->owns_handle(id);
}

static int module_state(uint64_t id) {
  return base_api()->module_state(id);
}

static int retire_library(JNIEnv *env, uint64_t id,
                          struct gw_loader_error *error) {
#ifdef GW_DOMAIN_JNI
  if (env && owns_handle(id) && gw_domain_borrowed()) {
    return enqueue_retirement(id, error);
  }
#endif
  return close_library(env, id, error);
}

static const struct gw_loader_api_v1 api = {
    GW_LOADER_ABI_V1, sizeof api,  open_image,   find_entry,
    close_library,    owns_handle, module_state, retire_library};

const struct gw_loader_api_v1 *gw_loader_query(uint32_t version,
                                               size_t minimum_size) {
  return version == GW_LOADER_ABI_V1 && minimum_size <= sizeof api ? &api
                                                                   : NULL;
}
