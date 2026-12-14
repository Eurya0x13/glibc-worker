/* Exercise the production borrowed loader's retirement error paths with a
 * VM double. Each invocation owns a process-wide loader instance. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "dlopen_backend.h"
#include "loader_backend_internal.h"

enum failure { CREATE_FAILURE, JOIN_FAILURE };
static enum failure mode;
static int pinned = -1, last_fd;
static unsigned creates, joins, attaches, detaches, closes;
static pthread_t retirement_thread;
static struct full_bridge counters;
static JNIEnv env;
static JavaVM vm;
JavaVM *gw_host_vm = &vm;

int gw_domain_borrowed(void) {
  return 1;
}

int __real_pthread_create(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);
int __real_pthread_join(pthread_t, void **);

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*run)(void *), void *arg) {
  creates++;
  if (mode == CREATE_FAILURE) {
    return EAGAIN;
  }

  int result = __real_pthread_create(thread, attributes, run, arg);
  if (!result) {
    retirement_thread = *thread;
  }
  return result;
}

int __wrap_pthread_join(pthread_t thread, void **value) {
  joins++;
  assert(mode == JOIN_FAILURE && pthread_equal(thread, retirement_thread) &&
         !value);
  return EINVAL;
}

static jint attach(JavaVM *self, JNIEnv **out, void *opaque) {
  assert(self == gw_host_vm && gw_loader_on_retirement_thread());
  const JavaVMAttachArgs *args = opaque;
  assert(args->version == JNI_VERSION_1_6 &&
         !strcmp(args->name, "glibc-worker-unload"));
  attaches++;
  *out = &env;
  return JNI_OK;
}

static jint detach(JavaVM *self) {
  assert(self == gw_host_vm && gw_loader_on_retirement_thread());
  detaches++;
  return JNI_OK;
}

static jboolean exception_check(JNIEnv *self) {
  assert(self == &env && gw_loader_on_retirement_thread());
  return JNI_FALSE;
}

static const struct JNIInvokeInterface vm_operations = {
    .AttachCurrentThreadAsDaemon = attach, .DetachCurrentThread = detach};
static const struct JNINativeInterface native_operations = {
    .ExceptionCheck = exception_check};

static int resolve(JNIEnv *self, const char *requested, char *image,
                   struct gw_loader_error *error, void *context) {
  (void)error;
  assert(self == &env && !context && !gw_loader_on_retirement_thread());
  last_fd = open(requested, O_RDONLY | O_CLOEXEC);
  assert(last_fd >= 0 && gw_loader_pin_image(last_fd));
  snprintf(image, GW_LOADER_PATH, "/proc/self/fd/%d", last_fd);
  return GW_OK;
}

static jint load(JNIEnv *self, uint64_t id, const char *image,
                 struct gw_loader_error *error) {
  (void)error;
  assert(self == &env && id && image[0] && !gw_loader_on_retirement_thread());
  pinned = last_fd;
  assert(fcntl(pinned, F_GETFD) >= 0);
  return JNI_VERSION_1_6;
}

static int close_image(JNIEnv *self, uint64_t id,
                       struct gw_loader_error *error) {
  (void)error;
  assert(self == &env && id && gw_loader_on_retirement_thread());
  assert(fcntl(pinned, F_GETFD) >= 0);
  closes++;
  return GW_OK;
}

static int find(JNIEnv *self, uint64_t id, const char *symbol,
                const char *binding, void **address,
                struct gw_loader_error *error) {
  (void)self;
  (void)id;
  (void)symbol;
  (void)binding;
  (void)address;
  (void)error;
  abort();
}

static uint64_t current_module(JNIEnv *self) {
  (void)self;
  abort();
}

int main(int argc, char **argv) {
  assert(argc == 2);
  assert(!strcmp(argv[1], "create-failure") ||
         !strcmp(argv[1], "join-failure"));
  mode = !strcmp(argv[1], "create-failure") ? CREATE_FAILURE : JOIN_FAILURE;
  vm = &vm_operations;
  env = &native_operations;
  const struct gw_loader_api_v1 *api =
      gw_loader_query(GW_LOADER_ABI_V1, sizeof *api);
  assert(api);

  const struct gw_loader_config config = {
      .transport = {load, close_image, find, current_module},
      .resolve_image = resolve,
      .counters = &counters,
  };
  struct gw_loader_error error;
  assert(gw_loader_configure(&config, &error) == GW_OK);
  assert(gw_loader_activate(&error) == GW_OK);

  char path[] = "/tmp/gw-retirement-worker-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0 && !close(fd));
  struct gw_loader_library library;
  assert(api->open(&env, path, GW_OPEN_GUEST, &library, &error) == GW_OK);
  struct gw_loader_library duplicate;
  assert(api->open(&env, path, GW_OPEN_GUEST, &duplicate, &error) == GW_ERROR);
  assert(error.code == GW_E_DUPLICATE && last_fd != pinned);
  assert(fcntl(last_fd, F_GETFD) == -1 && errno == EBADF);
  assert(fcntl(pinned, F_GETFD) >= 0);
  assert(!unlink(path));
  uint64_t id = library.handle;

  if (mode == CREATE_FAILURE) {
    assert(api->retire(&env, id, &error) == GW_ERROR);
    assert(error.code == GW_E_QUARANTINED && strstr(error.message, "schedule"));
    assert(api->module_state(id) == GW_MODULE_CLOSING);
    assert(atomic_load(&counters.active_modules) == 1 && !closes && !attaches);
    assert(api->retire(&env, id, &error) == GW_ERROR);
    assert(error.code == GW_E_QUARANTINED && creates == 1 && !joins);
  } else {
    assert(api->retire(&env, id, &error) == GW_OK);
    while (api->module_state(id) != GW_MODULE_STALE) {
      sched_yield();
    }

    assert(atomic_load(&counters.active_modules) == 0 && closes == 1);
    assert(fcntl(pinned, F_GETFD) == -1 && errno == EBADF);
    assert(gw_loader_stop(&error) == GW_ERROR);
    assert(error.code == GW_E_QUARANTINED && strstr(error.message, "join"));
    assert(creates == 1 && joins == 1);
    assert(!__real_pthread_join(retirement_thread, NULL));
    assert(attaches == 1 && detaches == 1);
  }

  assert(gw_dlopen_is_quarantined() && !gw_loader_on_retirement_thread());
  assert(gw_loader_stop(&error) == GW_ERROR && error.code == GW_E_QUARANTINED);
  assert(joins == (mode == JOIN_FAILURE ? 1 : 0));
  printf("{\"result\":\"PASS\",\"failure\":\"%s\"}\n", argv[1]);
}
