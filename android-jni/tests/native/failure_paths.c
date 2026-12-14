/* Production Host/Guest RPC with a VM double. No Android/TLS claim. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_internal.h"
#include "guest_internal.h"
#include "guest_image_registry.h"

static struct full_bridge bridge;
static struct host_context service_context;
static _Atomic int stop_server, mode;
static int domain_starts;

int gw_domain_context_start(struct host_context *ctx,
                            struct gw_adoption_failure *failure) {
  assert(ctx->id == 1);
  int action = atomic_load(&mode);
  assert(action == 2 || action == 3 || action == 4);
  ++domain_starts;
  if (action == 4) {
    *failure = (struct gw_adoption_failure){"vm-router", EBUSY};
    return JNI_ERR;
  }
  return action == 2 ? JNI_ENOMEM : JNI_OK;
}

int gw_domain_context_stop(struct host_context *ctx, int exiting) {
  (void)ctx;
  (void)exiting;
  return 0;
}

static int pending, last_class, globals_created, globals_deleted, weaks_created,
    weaks_deleted;
static _Atomic int fail_memory, fail_tls, tls_scope, fail_pages, fail_private;
static struct host_context *command_reentry;
static const char command_diagnostic[] = "outer command failed";
static const char *expected_diagnostic;
void *__real_calloc(size_t, size_t);

static _Atomic int fail_signature;
void *__real_malloc(size_t size);

void *__wrap_malloc(size_t size) {
  return atomic_load(&fail_signature) ? NULL : __real_malloc(size);
}

void *__wrap_calloc(size_t count, size_t size) {
  return atomic_load(&fail_private) ? NULL : __real_calloc(count, size);
}

void *__real_mmap(void *, size_t, int, int, int, off_t);

void *__wrap_mmap(void *p, size_t n, int prot, int flags, int fd, off_t off) {
  if (atomic_load(&fail_pages)) {
    errno = ENOMEM;
    return MAP_FAILED;
  }

  return __real_mmap(p, n, prot, flags, fd, off);
}

static unsigned checks;
#define CHECK(x) \
  do {           \
    assert(x);   \
    checks++;    \
  } while (0)

int __real_posix_memalign(void **, size_t, size_t);

int __wrap_posix_memalign(void **p, size_t alignment, size_t size) {
  return atomic_load(&fail_memory) ? ENOMEM
                                   : __real_posix_memalign(p, alignment, size);
}

int __real_pthread_setspecific(pthread_key_t, const void *);

int __wrap_pthread_setspecific(pthread_key_t key, const void *value) {
  if (!atomic_load(&tls_scope)) {
    return __real_pthread_setspecific(key, value);
  }
  return atomic_load(&fail_tls) ? ENOMEM : 0;
}

static jboolean has_exception(JNIEnv *e) {
  (void)e;
  return pending != 0;
}

static void clear_exception(JNIEnv *e) {
  (void)e;
  pending = 0;
}

static jthrowable exception(JNIEnv *e) {
  (void)e;
  return (jthrowable)(uintptr_t)pending;
}

static jclass find_class(JNIEnv *e, const char *name) {
  (void)e;
  if (command_reentry) {
    struct host_context *c = command_reentry;
    command_reentry = NULL;
    CHECK(c->depth == 0);
    CHECK(fh_command(c, FB_LOOKUP, 0, "reentry", NULL).i == 73);
    CHECK(c->depth == 0 && !c->command_error && !c->diagnostic[0]);
  }

  last_class = !strcmp(name, "java/lang/OutOfMemoryError") ? FB_FAILURE_MEMORY
               : !strcmp(name, "java/lang/StackOverflowError")
                   ? FB_FAILURE_DEPTH
               : !strcmp(name, "java/lang/IllegalArgumentException")
                   ? FB_FAILURE_ARGUMENT
                   : FB_FAILURE_STATE;

  return (jclass)(uintptr_t)last_class;
}

static jint throw_new(JNIEnv *e, jclass cls, const char *text) {
  (void)e;
  if (expected_diagnostic) {
    CHECK(!strcmp(text, expected_diagnostic));
    expected_diagnostic = NULL;
  }

  pending = (int)(uintptr_t)cls;
  return JNI_OK;
}

static void delete_local(JNIEnv *e, jobject v) {
  (void)e;
  (void)v;
}

static jobject new_global(JNIEnv *e, jobject v) {
  (void)e;
  globals_created++;
  return v;
}

static void delete_global(JNIEnv *e, jobject v) {
  (void)e;
  (void)v;
  globals_deleted++;
}

static jweak new_weak(JNIEnv *e, jobject v) {
  (void)e;
  weaks_created++;
  return (jweak)v;
}

static void delete_weak(JNIEnv *e, jweak v) {
  (void)e;
  (void)v;
  weaks_deleted++;
}

static jboolean same_object(JNIEnv *e, jobject a, jobject b) {
  (void)e;
  return a == b;
}
static const struct JNINativeInterface vm = {.ExceptionCheck = has_exception,
                                             .IsSameObject = same_object,
                                             .ExceptionClear = clear_exception,
                                             .ExceptionOccurred = exception,
                                             .FindClass = find_class,
                                             .ThrowNew = throw_new,
                                             .DeleteLocalRef = delete_local,
                                             .NewGlobalRef = new_global,
                                             .NewWeakGlobalRef = new_weak,
                                             .DeleteWeakGlobalRef = delete_weak,
                                             .DeleteGlobalRef = delete_global};
static JNIEnv environment = &vm;

static void serve_test_command(void) {
  struct fb_context *context = &bridge.ctx[0];
  struct fb_call *call = &context->call[0];
  int request = atomic_load_explicit(&call->request, memory_order_acquire);
  if (request == atomic_load(&call->response)) {
    return;
  }

  if (call->op == FB_NATIVE) {
    assert(request == INT_MIN && call->function == 29 && call->module == 31);
    assert(call->native_plan.count == 1 && call->native_plan.result == 'I' &&
           call->native_plan.types[0] == 'I' && call->args[1].i == 17);
    call->error = GW_E_ARGUMENT;
    call->result.i = 47;
    memcpy(call->diagnostic, command_diagnostic, sizeof command_diagnostic);
  } else {
    assert(request == INT_MIN + 1 && call->op == FB_LOOKUP);
    assert(!strcmp(call->sig, "reentry") && !call->args[0].j &&
           !call->result.j && !call->error && !call->diagnostic[0]);
    call->result.i = 73;
  }

  atomic_store_explicit(&call->response, request, memory_order_release);
  fb_event_notify(&context->host_event);
}

static void *server(void *unused) {
  (void)unused;
  gw_host_current = &service_context;

  while (!atomic_load(&stop_server)) {
    int action = atomic_load(&mode);
    struct fb_context *w = &bridge.ctx[1];
    int state = atomic_load_explicit(&w->state, memory_order_acquire);

    if (action == 1 && state == FB_GUEST_ATTACH) {
      w->attach_result = JNI_ENOMEM;
      atomic_store_explicit(&w->state, FB_ATTACH_FAILED, memory_order_release);
      fb_event_notify(&w->guest_event);
    }
    if (action == 4) {
      serve_test_command();
    }

    for (int i = -1; i < fb_frame_capacity(&bridge.ctx[0]); i++) {
      struct fb_rpc *r =
          i < 0 ? &bridge.ctx[0].emergency : fb_rpc_at(&bridge.ctx[0], i);
      if (atomic_load_explicit(&r->request, memory_order_acquire) !=
          atomic_load(&r->response)) {
        fh_service(&service_context, r);
      }
    }
    sched_yield();
  }
  return NULL;
}

/* Error construction can itself invoke JNI. Reuse the same production slot
   while the outer call still needs its result, error and diagnostic. */
static void reentrant_command_failure(void) {
  struct host_context c = {.env = &environment, .id = 0, .module = 31};
  struct fb_call *slot = &bridge.ctx[0].call[0];
  atomic_store(&slot->request, INT_MAX);
  atomic_store(&slot->response, INT_MAX);

  atomic_store(&mode, 4);
  command_reentry = &c;
  expected_diagnostic = command_diagnostic;
  jvalue input[] = {{.j = 0}, {.i = 17}};
  jvalue reply = fh_command(&c, FB_NATIVE, 29, "(I)I", input);
  atomic_store(&mode, 0);

  CHECK(!command_reentry && !expected_diagnostic);
  CHECK(reply.i == 47 && !c.depth && c.command_error == GW_E_ARGUMENT);
  CHECK(!strcmp(c.diagnostic, command_diagnostic) &&
        pending == FB_FAILURE_STATE);
  CHECK(atomic_load(&slot->request) == INT_MIN + 1 &&
        atomic_load(&slot->response) == INT_MIN + 1);
  pending = 0;
}

/* The caller leaves two slots free. Keep one in the outer frame and force
   pool growth to fail after the first reference in the inner frame. */
static void partial_local_args(void) {
  struct host_context c = {.env = &environment, .local_depth = 1};
  jobject value = (jobject)(uintptr_t)73;
  jobject outer = fh_add_ref(&c, value, H_LOCAL);
  c.local_depth = 2;
  jobject warm = fh_add_ref(&c, value, H_LOCAL);
  CHECK(outer && warm);
  fh_drop_token(warm);

  const int slots[] = {0, 2, FB_ARGS};
  jvalue args[FB_ARGS + 1] = {
      [0].l = value, [1].j = 81, [2].l = value, [FB_ARGS].l = value};
  int errors = atomic_load(&bridge.errors);
  atomic_store(&fail_memory, 1);
  fh_add_local_args(&c, args, slots, 3);
  atomic_store(&fail_memory, 0);

  CHECK(pending == FB_FAILURE_MEMORY && c.marshal_error == FB_FAILURE_MEMORY);
  CHECK(atomic_load(&bridge.errors) == errors + 2);
  CHECK(fh_ref(&c, args[0].l) == value && !args[2].l && !args[FB_ARGS].l);
  CHECK(args[1].j == 81 && atomic_load(&bridge.live_local) == 2);
  fh_drop_locals(&c, 2);
  CHECK(atomic_load(&bridge.live_local) == 1 && fh_ref(&c, outer) == value);

  pending = c.marshal_error = 0;
  args[0].l = args[2].l = args[FB_ARGS].l = value;
  fh_add_local_args(&c, args, slots, 3);
  CHECK(!pending && !c.marshal_error && atomic_load(&bridge.live_local) == 4);
  CHECK(args[0].l != args[2].l && args[0].l != args[FB_ARGS].l &&
        args[2].l != args[FB_ARGS].l);
  CHECK(fh_ref(&c, args[0].l) == value && fh_ref(&c, args[2].l) == value &&
        fh_ref(&c, args[FB_ARGS].l) == value);
  fh_drop_locals(&c, 2);
  CHECK(atomic_load(&bridge.live_local) == 1 && fh_ref(&c, outer) == value);
  fh_drop_locals(&c, 1);
  CHECK(!atomic_load(&bridge.live_local));
}

static void guest_image_registry(void) {
  const int slot = FB_MODULES - 1;
  const uint64_t original = FB_MODULE_TAG | (UINT64_C(1) << 8) | FB_MODULES;
  const uint64_t reused = original + (UINT64_C(1) << 8);
  const uint64_t malformed = original | GW_GUEST_IMAGE_MAPPED;
  static int image_handle, map_storage;
  struct link_map *map = (void *)&map_storage;
  struct gw_guest_image_mapping mapping = {&image_handle, map, 7};
  const struct gw_guest_image_hooks hooks = {0};
  void *handle = &image_handle;

  /* This fixture owns the slots exclusively before starting the worker. */
  CHECK(!gw_guest_image_reserve(malformed) && gw_guest_image_reserve(original));
  CHECK(gw_guest_image_probe(slot, original) == GW_GUEST_IMAGE_RESERVED);
  CHECK(gw_guest_image_handle(original, &handle) && !handle);
  CHECK(!gw_guest_image_begin_close(original, &handle));
  gw_guest_image_record_mapping(original, &mapping);
  CHECK(gw_guest_image_probe(slot, original) == GW_GUEST_IMAGE_CALLABLE);
  CHECK(gw_guest_image_probe(slot, malformed) == GW_GUEST_IMAGE_STALE);
  CHECK(gw_guest_image_provider(map, 7) == original);
  CHECK(!gw_guest_image_commit(original));
  CHECK(gw_guest_image_record_hooks(original, &hooks));
  gw_guest_onload on_load;
  CHECK(gw_guest_image_load_hook(original, &on_load) && !on_load);
  CHECK(gw_guest_image_commit(original) && !gw_guest_image_commit(original));

  gw_guest_onunload on_unload;
  CHECK(gw_guest_image_prepare_unload(original, 0, &on_unload) ==
            GW_GUEST_UNLOAD_INVOKE &&
        !on_unload);
  CHECK(gw_guest_image_probe(slot, original) == GW_GUEST_IMAGE_CALLABLE);
  CHECK(gw_guest_image_prepare_unload(original, 1, &on_unload) ==
        GW_GUEST_UNLOAD_SKIP);
  CHECK(gw_guest_image_begin_close(original, &handle) &&
        handle == &image_handle);
  CHECK(!gw_guest_image_begin_close(original, &handle));
  gw_guest_image_finish_close(original, 1);
  CHECK(gw_guest_image_probe(slot, original) == GW_GUEST_IMAGE_STALE);

  CHECK(gw_guest_image_reserve(reused));
  mapping.serial = 8; /* GNU ld.so can reuse the same link_map address. */
  gw_guest_image_record_mapping(reused, &mapping);
  CHECK(gw_guest_image_probe(slot, reused) == GW_GUEST_IMAGE_CALLABLE &&
        gw_guest_image_probe(slot, original) == GW_GUEST_IMAGE_STALE);
  CHECK(!gw_guest_image_provider(map, 7) &&
        gw_guest_image_provider(map, 8) == reused);
  CHECK(gw_guest_image_begin_close(reused, &handle) && handle == &image_handle);
  gw_guest_image_finish_close(reused, 0);
  CHECK(!gw_guest_image_reserve(reused + (UINT64_C(1) << 8)));
  CHECK(!gw_guest_image_handle(reused, &handle) && !handle);
  CHECK(gw_guest_image_provider(map, 8) == reused);

  const uint64_t empty_abort = FB_MODULE_TAG | (UINT64_C(1) << 8) | 1;
  CHECK(gw_guest_image_reserve(empty_abort));
  gw_guest_image_record_mapping(empty_abort, NULL);
  CHECK(gw_guest_image_begin_close(empty_abort, &handle) && !handle);
  gw_guest_image_finish_close(empty_abort, 1);
  CHECK(gw_guest_image_probe(0, empty_abort) == GW_GUEST_IMAGE_STALE);
}

static jlong long_utf_length(JNIEnv *env, jstring text) {
  assert(env == &environment && text == (jstring)(uintptr_t)123);
  return INT64_C(0x1000000ab);
}

static jint empty_sentinel;
static jint *empty_elements(JNIEnv *env, jintArray array, jboolean *copy) {
  CHECK(env == &environment && (uintptr_t)array == 123);
  if (copy && gw_host_jni_version != GW_JNI_8) *copy = JNI_FALSE;
  return &empty_sentinel;
}

static void release_empty(JNIEnv *env, jintArray array, jint *value, jint mode) {
  CHECK(env == &environment && (uintptr_t)array == 123);
  CHECK(value == &empty_sentinel && mode == JNI_ABORT);
}

static void jni_extensions(void) {
  const jint versions[] = {GW_JNI_8, GW_JNI_LEGACY_MAX, GW_JNI_21, GW_JNI_24};
  for (size_t i = 0; i < sizeof versions / sizeof versions[0]; ++i) {
    CHECK(gw_jni_routed_slots(versions[i]) == 233 + i);
    CHECK(full_guest_start(&bridge, versions[i]) == 0);
    for (size_t j = 0; j < sizeof versions / sizeof versions[0]; ++j) {
      void *env = (void *)(uintptr_t)1;
      CHECK(fg_vm->GetEnv(&fg_vm, &env, versions[j]) ==
            (j <= i ? JNI_OK : JNI_EVERSION));
      CHECK(env == (j <= i ? &fg_env : NULL));
    }
  }
  CHECK(gw_jni_negotiate(GW_JNI_24) == GW_JNI_LEGACY_MAX);
  CHECK(!gw_jni_routed_slots(0x00110000));
  CHECK(!gw_jni_routed_slots(0x00190000));
  CHECK(full_guest_start(&bridge, 0x00110000) == EPROTO);
  CHECK(full_guest_start(&bridge, 0x00190000) == EPROTO);

  /* Exercise the generated RPC and token decoding without allocating a
     multi-gigabyte Java string. No truncation to the older jsize result. */
  struct {
    struct JNINativeInterface base;
    void *module, *virtual_thread;
    jlong (*length)(JNIEnv *, jstring);
  } extended = {.base = vm, .length = long_utf_length};
  extended.base.GetIntArrayElements = empty_elements;
  extended.base.ReleaseIntArrayElements = release_empty;
  environment = &extended.base;
  gw_host_jni_version = GW_JNI_24;
  jobject token = fh_add_ref(&service_context, (jobject)(uintptr_t)123, H_GLOBAL);
  CHECK(token);
  jlong (*length)(JNIEnv *, jstring) =
      ((void **)fg_env)[GW_JNI_SLOT_UTF_LENGTH_LONG];
  CHECK(length(&fg_env, (jstring)token) == INT64_C(0x1000000ab));
  for (size_t i = 0; i < sizeof versions / sizeof versions[0]; ++i) {
    gw_host_jni_version = versions[i];
    CHECK(full_guest_start(&bridge, versions[i]) == 0);
    jboolean copy = 0x5a;
    jint *ptr = fg_env->GetIntArrayElements(&fg_env, (jintArray)token, &copy);
    CHECK(ptr == &empty_sentinel);
    CHECK(copy == (versions[i] == GW_JNI_8 ? 0x5a : JNI_FALSE));
    fg_env->ReleaseIntArrayElements(&fg_env, (jintArray)token, ptr, JNI_ABORT);
  }
  fh_drop_token(token);
  environment = &vm;
}

int main(void) {
  guest_image_registry();
  gw_host_bridge = &bridge;
  atomic_store(&bridge.running, 1);
  gw_host_jni_version = 0x00010008;
  service_context = (struct host_context){.env = &environment, .id = 0};
  CHECK(full_guest_start(&bridge, JNI_VERSION_1_4) == EPROTO);
  CHECK(full_guest_start(&bridge, 0x00010008) == 0);
  pthread_t worker;
  assert(!pthread_create(&worker, NULL, server, NULL));
  JNIEnv *guest = &fg_env;
  CHECK((*guest)->GetVersion(guest) == 0x00010008);
  reentrant_command_failure();

  /* Failed frame growth uses an allocation-independent emergency RPC. */
  gdepth = FB_DEPTH;
  atomic_store(&fail_pages, 1);
  CHECK((*guest)->RegisterNatives(guest, NULL, NULL, 0) == JNI_ERR);
  CHECK((*guest)->ExceptionCheck(guest) && pending == FB_FAILURE_MEMORY);
  jthrowable token = (*guest)->ExceptionOccurred(guest);
  CHECK(token);
  (*guest)->ExceptionClear(guest);
  (*guest)->DeleteLocalRef(guest, token);
  CHECK(!(*guest)->ExceptionCheck(guest));
  gdepth = 0;
  atomic_store(&fail_pages, 0);
  CHECK((*guest)->GetVersion(guest) == 0x00010008);

  /* Fill the reserve, fail growth after VM NewGlobalRef, and verify rollback.
   */
  const size_t count = 16384;
  jobject *tokens = calloc(count, sizeof *tokens);
  assert(tokens);
  for (size_t i = 0; i < count; i++) {
    tokens[i] =
        fh_add_ref(&service_context, (jobject)(uintptr_t)(i + 100), H_GLOBAL);
    assert(tokens[i]);
  }
  atomic_store(&fail_memory, 1);
  CHECK(!(*guest)->NewGlobalRef(guest, tokens[0]));
  atomic_store(&fail_memory, 0);
  CHECK((*guest)->ExceptionCheck(guest) && pending == FB_FAILURE_MEMORY);
  (*guest)->ExceptionClear(guest);
  CHECK(globals_created == 1 && globals_deleted == 1 &&
        atomic_load(&bridge.live_global) == (int)count);
  atomic_store(&fail_memory, 1);
  CHECK(!fh_add_id(&service_context, (void *)(uintptr_t)77, H_METHOD, "()I",
                   (jclass)(uintptr_t)88));
  atomic_store(&fail_memory, 0);
  CHECK(pending == FB_FAILURE_MEMORY && weaks_created == 1 &&
        weaks_deleted == 1 && !atomic_load(&bridge.id_cache_weak));
  pending = 0;
  for (size_t i = 0; i < count; i++) {
    CHECK(fh_ref(&service_context, tokens[i]) == (jobject)(uintptr_t)(i + 100));
  }
  fh_drop_token(tokens[count - 1]);
  fh_drop_token(tokens[count - 2]);
  partial_local_args();
  for (size_t i = 0; i < count - 2; i++) {
    fh_drop_token(tokens[i]);
  }
  free(tokens);
  sweep_ids(&environment, 1);

  /* A free handle slot is not enough: index growth can fail independently.
     Preserve the pending exception and roll back both the token and weak. */
  jobject anchor =
      fh_add_ref(&service_context, (jobject)(uintptr_t)99, H_GLOBAL);
  CHECK(anchor);
  int weak_created_before = weaks_created, weak_deleted_before = weaks_deleted;
  pending = FB_FAILURE_ARGUMENT;
  atomic_store(&fail_memory, 1);
  CHECK(!fh_add_id(&service_context, (void *)(uintptr_t)77, H_METHOD, "()I",
                   (jclass)(uintptr_t)88));
  atomic_store(&fail_memory, 0);
  CHECK(pending == FB_FAILURE_ARGUMENT &&
        weaks_created == weak_created_before + 1 &&
        weaks_deleted == weak_deleted_before + 1 &&
        !atomic_load(&bridge.id_cache_weak));
  pending = 0;
  int previous_weaks = weaks_deleted;
  atomic_store(&fail_signature, 1);
  CHECK(!fh_add_id(&service_context, (void *)(uintptr_t)77, H_METHOD, "()I",
                   (jclass)(uintptr_t)88));
  atomic_store(&fail_signature, 0);
  CHECK(pending == FB_FAILURE_MEMORY && weaks_deleted == previous_weaks + 1 &&
        !atomic_load(&bridge.id_cache_weak));
  pending = 0;

  jobject recovered_id = fh_add_id(&service_context, (void *)(uintptr_t)77,
                                   H_METHOD, "()I", (jclass)(uintptr_t)88);
  CHECK(recovered_id && atomic_load(&bridge.id_cache_weak) == 1);
  CHECK(fh_add_id(&service_context, (void *)(uintptr_t)77, H_METHOD, "()I",
                  (jclass)(uintptr_t)88) == recovered_id);
  sweep_ids(&environment, 1);
  CHECK(!atomic_load(&bridge.id_cache_weak) &&
        fh_ref(&service_context, anchor) == (jobject)(uintptr_t)99);
  fh_drop_token(anchor);
  sweep_ids(&environment, 1);

  pending = FB_FAILURE_ARGUMENT;
  fh_throw(&environment, FB_FAILURE_MEMORY, "must preserve original");
  CHECK(pending == FB_FAILURE_ARGUMENT);
  pending = 0;
  atomic_store(&tls_scope, 1);
  for (int i = 1; i < FB_CONTEXTS; i++) {
    atomic_store(&bridge.ctx[i].state, FB_RUNNING);
  }
  struct gw_loader_error error = {0};
  atomic_store(&fail_pages, 1);
  CHECK(!fh_context(&environment, &error) && error.code == GW_E_CAPACITY &&
        pending == FB_FAILURE_MEMORY);
  pending = 0;
  atomic_store(&fail_pages, 0);
  atomic_store(&bridge.ctx[1].state, FB_FREE);
  atomic_store(&fail_private, 1);
  CHECK(!fh_context(&environment, &error) && error.code == GW_E_CAPACITY &&
        pending == FB_FAILURE_MEMORY &&
        atomic_load(&bridge.ctx[1].state) == FB_FREE);
  pending = 0;
  atomic_store(&fail_private, 0);
  atomic_store(&fail_tls, 1);
  CHECK(!fh_context(&environment, &error) && error.code == GW_E_CAPACITY &&
        pending == FB_FAILURE_MEMORY);
  CHECK(!gw_host_current && atomic_load(&bridge.ctx[1].state) == FB_FREE);
  pending = 0;
  atomic_store(&fail_tls, 0);
  atomic_store(&mode, 4);
  CHECK(!fh_context(&environment, &error) && error.code == GW_E_BRIDGE &&
        pending == FB_FAILURE_STATE && strstr(error.message, "stage=vm-router") &&
        strstr(error.message, "slot=1 "));
  CHECK(!gw_host_current && atomic_load(&bridge.ctx[1].state) == FB_FREE);
  pending = 0;
  atomic_store(&mode, 2);
  CHECK(!fh_context(&environment, &error) && error.code == GW_E_CAPACITY &&
        pending == FB_FAILURE_MEMORY);
  CHECK(!gw_host_current && atomic_load(&bridge.ctx[1].state) == FB_FREE);
  pending = 0;

  atomic_store(&mode, 1);
  gid = -1;
  JNIEnv *attached = (void *)(uintptr_t)1;
  CHECK(fg_vm->AttachCurrentThread(&fg_vm, &attached, NULL) == JNI_ENOMEM &&
        !attached && gid == -1);
  atomic_store(&mode, 0);
  atomic_store(&bridge.ctx[1].state, FB_FREE);
  gid = 0;
  atomic_store(&mode, 3);
  CHECK(fh_context(&environment, &error));
  CHECK(gw_host_current && gw_host_current->id == 1);
  gw_host_current = NULL;
  atomic_store(&bridge.ctx[1].state, FB_FREE);
  atomic_store(&mode, 0);

  atomic_store(&tls_scope, 0);
  jni_extensions();
  atomic_store(&stop_server, 1);
  assert(!pthread_join(worker, NULL));
  CHECK(domain_starts == 3);
  CHECK(!atomic_load(&bridge.live_local) && !atomic_load(&bridge.live_global));
  printf(
      "{\"result\":\"PASS\",\"checks\":%u,\"depth_recovery\":true,\"oom_"
      "rollback\":true,\"id_index_oom_rollback\":true,\"context_status\":true,"
      "\"guest_image_registry\":true}"
      "\n",
      checks);
}
