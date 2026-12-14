/* Production Host lifecycle with a VM double. Each terminal case owns a PID;
   this does not execute a GNU Guest or establish Android/JRE compatibility. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "host_bridge.h"
#include "bootstrap_wire.h"
#include "host_internal.h"
#include "host_lifecycle.h"
#include "jni_vm_adapter.h"
#include "dlopen_backend.h"

static int mode, created, deleted, loader_busy;
static void wait_for_peer(void);
static int release_attempts;
static _Atomic int thread_exits;

int gw_domain_context_start(struct host_context *ctx,
                            struct gw_adoption_failure *failure) {
  (void)failure;
  assert(!mode && ctx->id > 0);
  return JNI_OK;
}

int gw_domain_context_stop(struct host_context *ctx, int exiting) {
  assert(!mode && ctx == gw_host_current);
  if (exiting) {
    atomic_fetch_add(&thread_exits, 1);
    return 0;
  }
  if (++release_attempts == 1) {
    wait_for_peer(); /* Owner attempts shutdown while release is active. */
    wait_for_peer();
    return EBUSY;
  }
  return 0;
}

static JavaVM target_vm;
static struct full_bridge *startup;
static struct gw_jni_bootstrap boot;
static const char startup_path[] = "unused";
static const struct gw_host_bridge_config options = {
    .abi_version = GW_HOST_BRIDGE_CONFIG_V2,
    .struct_size = sizeof options,
    .native_directory = startup_path,
    .image_catalog = startup_path};

void *__real_mmap(void *, size_t, int, int, int, off_t);

void *__wrap_mmap(void *p, size_t n, int prot, int flags, int fd, off_t off) {
  if (mode == 1) {
    errno = ENOMEM;
    return MAP_FAILED;
  }

  return __real_mmap(p, n, prot, flags, fd, off);
}

int __real_pthread_create(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);

int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a,
                          void *(*fn)(void *), void *p) {
  return mode == 4 ? EAGAIN : __real_pthread_create(t, a, fn, p);
}

int __real_pthread_join(pthread_t, void **);

int __wrap_pthread_join(pthread_t t, void **p) {
  return mode == 5 ? EINVAL : __real_pthread_join(t, p);
}

int __real_gw_loader_stop(struct gw_loader_error *);

int __wrap_gw_loader_stop(struct gw_loader_error *error) {
  if (loader_busy == 2) {
    wait_for_peer(); /* Caller attempts release while shutdown is active. */
    wait_for_peer();
  }
  return loader_busy ? gw_dlopen_fail(error, GW_E_BUSY, "injected loader busy")
                     : __real_gw_loader_stop(error);
}

static jint version(JNIEnv *env) {
  (void)env;
  return mode == 2 ? JNI_VERSION_1_4 : 0x00010008;
}

static jint get_vm(JNIEnv *env, JavaVM **vm) {
  (void)env;
  *vm = &target_vm;
  return JNI_OK;
}

static jclass find_class(JNIEnv *env, const char *name) {
  (void)env;
  (void)name;
  return (jclass)(uintptr_t)1;
}

static jobject new_global(JNIEnv *env, jobject ref) {
  (void)env;
  created++;
  return ref;
}

static void delete_global(JNIEnv *env, jobject ref) {
  (void)env;
  (void)ref;
  deleted++;
}

static void delete_local(JNIEnv *env, jobject ref) {
  (void)env;
  (void)ref;
}

static jmethodID get_method(JNIEnv *env, jclass cls, const char *name,
                            const char *sig) {
  (void)env;
  (void)cls;
  (void)name;
  (void)sig;

  return (jmethodID)(uintptr_t)1;
}

static jbyteArray new_byte_array(JNIEnv *env, jsize length) {
  (void)env;
  assert(length == sizeof startup_path - 1);
  return (jbyteArray)(uintptr_t)2;
}

static void set_byte_array_region(JNIEnv *env, jbyteArray array, jsize start,
                                  jsize length, const jbyte *data) {
  (void)env;
  assert(array == (jbyteArray)(uintptr_t)2);
  assert(!start && length == sizeof startup_path - 1);
  assert(!memcmp(data, startup_path, length));
}

static void call_void(JNIEnv *env, jclass cls, jmethodID method, ...) {
  (void)env;
  (void)cls;
  (void)method;
}

static jboolean exception_check(JNIEnv *env) {
  (void)env;
  return JNI_FALSE;
}

static jint throw_new(JNIEnv *env, jclass cls, const char *message) {
  (void)env;
  (void)cls;
  (void)message;
  return JNI_OK;
}
static const struct JNINativeInterface vm = {
    .GetVersion = version,
    .GetJavaVM = get_vm,
    .FindClass = find_class,
    .NewGlobalRef = new_global,
    .DeleteGlobalRef = delete_global,
    .DeleteLocalRef = delete_local,
    .GetStaticMethodID = get_method,
    .NewByteArray = new_byte_array,
    .SetByteArrayRegion = set_byte_array_region,
    .CallStaticVoidMethod = call_void,
    .ExceptionCheck = exception_check,
    .ThrowNew = throw_new};
static JNIEnv env = &vm;

static int install(JNIEnv *e, const char *dir, const char *path,
                   struct gw_loader_error *error) {
  (void)e;
  (void)dir;
  (void)path;

  return mode == 3 ? gw_dlopen_fail(error, GW_E_BRIDGE, "install failed")
                   : GW_OK;
}

static int restore(JNIEnv *e, struct gw_loader_error *error) {
  (void)e;
  return gw_dlopen_fail(error, GW_E_BRIDGE, "restore failed");
}
static const struct gw_jni_vm_adapter_v1 adapter = {
    GW_JNI_VM_ADAPTER_V1, sizeof adapter, install, restore};
static const struct gw_jni_vm_adapter_v1 rival = {
    GW_JNI_VM_ADAPTER_V1, sizeof rival, install, restore};

static void *foreign_lifecycle(void *unused) {
  (void)unused;

  assert(full_host_state() == GW_HOST_STARTED);
  assert(full_host_ready(&boot) == JNI_ERR);
  assert(full_host_shutdown() == JNI_ERR);
  assert(!gw_host_current);

  return NULL;
}

static pthread_barrier_t start_barrier;
static _Atomic int winners;

struct registration_attempt {
  const struct gw_jni_vm_adapter_v1 *candidate;
  int result;
};

static void wait_for_peer(void) {
  int rc = pthread_barrier_wait(&start_barrier);
  assert(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *release_application(void *unused) {
  (void)unused;
  JNIEnv other = &vm;
  assert(!fh_release_application_context(&env));
  struct host_context *c = fh_context(&env, NULL);
  assert(c && c->id > 0);
  assert(fh_release_application_context(&other) == EINVAL);
  c->critical = 1;
  assert(fh_release_application_context(&env) == EBUSY);
  c->critical = 0;
  c->depth = 1;
  assert(fh_release_application_context(&env) == EBUSY);
  c->depth = 0;
  wait_for_peer();
  wait_for_peer();
  assert(fh_release_application_context(&env) == EBUSY);
  assert(gw_host_current == c && !release_attempts);
  wait_for_peer();
  wait_for_peer();
  assert(fh_release_application_context(&env) == EBUSY);
  assert(gw_host_current == c && release_attempts == 1);
  assert(!fh_release_application_context(&env));
  assert(!gw_host_current && release_attempts == 2);
  assert(!fh_release_application_context(&env));
  return NULL;
}

/* Keep more application threads alive than fit in the inline slots.
   Repeated entry must reuse the thread's context. Exit without explicitly
   detaching so only the production TLS destructor can return each slot. */
static void *application_thread(void *unused) {
  (void)unused;
  JNIEnv local = &vm;
  struct host_context *ctx = fh_context(&local, NULL);
  assert(ctx && ctx->id > 0);
  wait_for_peer();
  assert(fh_context(&local, NULL) == ctx);
  return NULL;
}

static void race_thread_exit(void) {
  enum { count = FB_CONTEXTS + 8 };
  pthread_t threads[count];
  assert(!pthread_barrier_init(&start_barrier, NULL, count));
  int capacity = 0;
  for (int round = 1; round <= 4; ++round) {
    for (int i = 0; i < count; ++i)
      assert(!pthread_create(&threads[i], NULL, application_thread, NULL));
    for (int i = 0; i < count; ++i)
      assert(!pthread_join(threads[i], NULL));
    assert(atomic_load(&thread_exits) == round * count);
    if (!capacity) capacity = fb_context_capacity(gw_host_bridge);
    assert(capacity > count && capacity == fb_context_capacity(gw_host_bridge));
    for (int i = 1; i < capacity; ++i)
      assert(atomic_load(&fb_context_at(gw_host_bridge, i)->state) == FB_FREE);
  }
  assert(!pthread_barrier_destroy(&start_barrier));
}

static void race_detach(void) {
  pthread_t t;
  assert(!fh_release_application_context(&env));
  assert(gw_host_current && !gw_host_current->id);
  assert(!pthread_barrier_init(&start_barrier, NULL, 2));
  assert(!pthread_create(&t, NULL, release_application, NULL));
  wait_for_peer();
  loader_busy = 2;
  assert(full_host_shutdown() == JNI_ERR);
  loader_busy = 0;
  wait_for_peer();
  wait_for_peer();
  assert(full_host_shutdown() == JNI_ERR);
  wait_for_peer();
  assert(!pthread_join(t, NULL));
  assert(!pthread_barrier_destroy(&start_barrier));
  assert(full_host_state() == GW_HOST_READY && !deleted);
}

static void *race_registration(void *opaque) {
  struct registration_attempt *attempt = opaque;
  wait_for_peer();
  attempt->result = gw_jni_register_vm_adapter(attempt->candidate);
  return NULL;
}

static _Atomic(uintptr_t) private_slot;
static _Atomic unsigned discarded_slots;

static void *contended_slot_allocate(void) {
  /* Both callers must observe an empty slot before either may publish. */
  wait_for_peer();
  void *allocation = malloc(1);
  assert(allocation);
  return allocation;
}

static void discard_slot(void *candidate) {
  atomic_fetch_add(&discarded_slots, 1);
  free(candidate);
}

static void *race_slot_publication(void *unused) {
  (void)unused;
  return gw_host_slot_lookup(&private_slot, contended_slot_allocate,
                             discard_slot);
}

static void race_host_admission(void) {
  struct gw_host_bridge_config selected = options;
  selected.flags = GW_HOST_VM_ADAPTER;
  assert(full_host_start(&startup, &env, &selected) == JNI_ERR);
  assert(full_host_state() == GW_HOST_NEW);

  struct registration_attempt attempts[] = {{&adapter, GW_ERROR},
                                            {&rival, GW_ERROR}};
  pthread_t threads[2];
  assert(!pthread_barrier_init(&start_barrier, NULL, 2));
  for (int i = 0; i < 2; i++) {
    assert(!pthread_create(&threads[i], NULL, race_registration, &attempts[i]));
  }
  for (int i = 0; i < 2; i++) {
    assert(!pthread_join(threads[i], NULL));
  }
  int winner = attempts[0].result == GW_OK ? 0 : 1;
  assert(attempts[winner].result == GW_OK &&
         attempts[1 - winner].result == GW_ERROR);
  assert(gw_jni_register_vm_adapter(attempts[1 - winner].candidate) ==
         GW_ERROR);
  assert(gw_jni_register_vm_adapter(attempts[winner].candidate) == GW_OK);

  void *slots[2];
  for (int i = 0; i < 2; i++) {
    assert(!pthread_create(&threads[i], NULL, race_slot_publication, NULL));
  }
  for (int i = 0; i < 2; i++) {
    assert(!pthread_join(threads[i], &slots[i]));
  }
  assert(!pthread_barrier_destroy(&start_barrier));
  assert(slots[0] && slots[0] == slots[1] &&
         atomic_load(&discarded_slots) == 1);
  assert(gw_host_slot_lookup(&private_slot, NULL, discard_slot) == slots[0]);
  free((void *)atomic_exchange(&private_slot, 0));
}

static void simulate_bootstrap(void) {
  boot.magic = GW_JNI_BOOTSTRAP_MAGIC;
  boot.version = GW_JNI_BOOTSTRAP_VERSION;
  boot.size = sizeof boot;
  boot.jni_version = (uint32_t)gw_host_jni_version;
  gw_jni_boot_complete(&boot, 0, 0);
}

static void *race_start(void *unused) {
  (void)unused;
  int rc = pthread_barrier_wait(&start_barrier);
  assert(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);

  if (full_host_start(&startup, &env, &options) == JNI_OK) {
    atomic_fetch_add(&winners, 1);
    simulate_bootstrap();
    assert(full_host_ready(&boot) == JNI_OK);
    assert(full_host_shutdown() == JNI_OK);
  }

  return NULL;
}

static void run_case(void) {
  assert(full_host_state() == GW_HOST_NEW);

  if (mode == 9) {
    race_host_admission();
    return;
  }

  if (mode == 8) {
    pthread_t threads[2];
    assert(!pthread_barrier_init(&start_barrier, NULL, 2));
    for (int i = 0; i < 2; i++) {
      assert(!pthread_create(&threads[i], NULL, race_start, NULL));
    }
    for (int i = 0; i < 2; i++) {
      assert(!pthread_join(threads[i], NULL));
    }
    assert(!pthread_barrier_destroy(&start_barrier));
    assert(atomic_load(&winners) == 1 && full_host_state() == GW_HOST_STOPPED);
    assert(created == 2 && deleted == created);
    return;
  }

  assert(full_host_shutdown() == JNI_ERR && full_host_ready(&boot) == JNI_ERR);
  assert(full_host_start(NULL, &env, &options) == JNI_ERR);
  assert(full_host_state() == GW_HOST_NEW);

  struct gw_host_bridge_config selected = options;
  if (mode == 3 || mode == 6) {
    assert(gw_jni_register_vm_adapter(&adapter) == GW_OK);
    selected.flags = GW_HOST_VM_ADAPTER;
  }
  int started = full_host_start(&startup, &env, &selected);
  if (mode >= 1 && mode <= 4) {
    assert(started == JNI_ERR);
  } else {
    assert(started == JNI_OK && full_host_state() == GW_HOST_STARTED);
    if (!mode) {
      pthread_t t;
      assert(!pthread_create(&t, NULL, foreign_lifecycle, NULL));
      assert(!pthread_join(t, NULL));
      assert(full_host_start(&startup, &env, &selected) == JNI_ERR);
    }

    if (mode != 7) {
      simulate_bootstrap();
    }

    int ready = full_host_ready(&boot);
    if (mode == 7) {
      assert(ready == JNI_ERR);
    } else {
      assert(ready == JNI_OK && full_host_state() == GW_HOST_READY);
      assert(full_host_ready(&boot) == JNI_ERR);
      if (!mode) {
        race_detach();
        race_thread_exit();
        assert(atomic_load(&gw_host_bridge->ctx[1].state) == FB_FREE);
        fb_context_reset(&gw_host_bridge->ctx[1]);
        atomic_store(&gw_host_bridge->ctx[1].state, FB_RUNNING);
        atomic_store(&gw_host_bridge->ctx[1].call[0].request, 1);
        assert(full_host_shutdown() == JNI_ERR);
        atomic_store(&gw_host_bridge->ctx[1].call[0].response, 1);
        atomic_store(&gw_host_bridge->ctx[1].rpc[0].active, 1);
        assert(full_host_shutdown() == JNI_ERR);
        atomic_store(&gw_host_bridge->ctx[1].rpc[0].active, 0);
        assert(fb_ensure_frame(&gw_host_bridge->ctx[1], FB_DEPTH + 1));
        struct fb_call *deep = fb_call_at(&gw_host_bridge->ctx[1], FB_DEPTH);
        atomic_store(&deep->request, 1);
        assert(full_host_shutdown() == JNI_ERR);
        atomic_store(&deep->response, 1);
        atomic_store(&gw_host_bridge->ctx[1].emergency.request, 1);
        assert(full_host_shutdown() == JNI_ERR);
        atomic_store(&gw_host_bridge->ctx[1].emergency.response, 1);
        atomic_store(&gw_host_bridge->ctx[1].origin, 1);
        assert(full_host_shutdown() == JNI_ERR);
        atomic_store(&gw_host_bridge->ctx[1].origin, 0);
        atomic_store(&gw_host_bridge->ctx[1].state, FB_RESERVED);
        assert(full_host_shutdown() == JNI_ERR);
        atomic_store(&gw_host_bridge->ctx[1].state, FB_RUNNING);
        gw_host_current->depth = 1;
        assert(full_host_shutdown() == JNI_ERR);
        gw_host_current->depth = 0;
        assert(full_host_state() == GW_HOST_READY && !deleted);

        loader_busy = 1;
        assert(full_host_shutdown() == JNI_ERR);
        assert(full_host_state() == GW_HOST_READY && !deleted);
        loader_busy = 0;
      }
      int stopped = full_host_shutdown();
      assert(stopped == (mode ? JNI_ERR : JNI_OK));
    }
  }

  if (mode) {
    assert(full_host_state() == GW_HOST_QUARANTINED);
    /* Image policy is released before the injected join failure, after all
       callers are quiescent. The helper reference remains retained. */
    assert(deleted == (mode == 5 ? 1 : 0));
  } else {
    assert(full_host_state() == GW_HOST_STOPPED && !gw_host_current);
    assert(created == 2 && deleted == created);
    assert(gw_host_bridge); /* Published mapping intentionally retained. */
  }

  assert(full_host_shutdown() == JNI_ERR && full_host_ready(&boot) == JNI_ERR);
  assert(full_host_start(&startup, &env, &selected) == JNI_ERR);
  assert(gw_jni_register_vm_adapter(&adapter) == GW_ERROR);
}

int main(void) {
  for (mode = 0; mode < 10; mode++) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      run_case();
      _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
      fprintf(stderr, "lifecycle case %d failed\n", mode);
      return 1;
    }
  }

  puts(
      "{\"result\":\"PASS\",\"scenarios\":10,\"singleton\":true,"
      "\"concurrent_start_excluded\":true,"
      "\"concurrent_adapter_registration\":true,\"concurrent_private_slot\":"
      "true,"
      "\"busy_shutdown_retry\":true,"
      "\"concurrent_detach_excluded\":true,"
      "\"owner_thread\":true,\"terminal_shutdown\":true,"
      "\"startup_failure_retained\":true,\"unsafe_shutdown_retained\":true}");
}
