/* Isolated ownership and budget regression with a minimal VM. Real HotSpot
 * tests cover the eight primitive types and JVM exception semantics. */
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "array_copy_abi.h"
#include "array_copy_policy.h"
#include "host_internal.h"

struct array {
  jsize length;
  jbyte *data;
};

static _Atomic unsigned fallback_gets, fallback_releases;
static _Atomic unsigned locks;
static _Atomic unsigned exception_checks;
static _Thread_local jthrowable pending;
static int fail_region;
static int fail_cache_allocation;

void *__real_malloc(size_t);
int __real_pthread_mutex_lock(pthread_mutex_t *);

int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
  atomic_fetch_add(&locks, 1);
  return __real_pthread_mutex_lock(mutex);
}

void *__wrap_malloc(size_t bytes) {
  if (fail_cache_allocation && bytes == 1048576) {
    fail_cache_allocation = 0;
    errno = ENOMEM;
    return NULL;
  }
  return __real_malloc(bytes);
}

static jsize length(JNIEnv *env, jarray a) {
  (void)env;
  return ((struct array *)a)->length;
}

static jboolean exception(JNIEnv *env) {
  (void)env;
  ++exception_checks;
  return pending != NULL;
}

static jthrowable occurred(JNIEnv *env) {
  (void)env;
  return pending;
}

static void clear(JNIEnv *env) {
  (void)env;
  pending = NULL;
}

static jint throw_it(JNIEnv *env, jthrowable t) {
  (void)env;
  pending = t;
  return 0;
}

static void drop(JNIEnv *env, jobject o) {
  (void)env;
  (void)o;
}

static void get_region(JNIEnv *env, jbyteArray a, jsize start, jsize n,
                       jbyte *p) {
  (void)env;
  if (fail_region) {
    pending = (jthrowable)1;
    return;
  }
  memcpy(p, ((struct array *)a)->data + start, (size_t)n);
}

static void set_region(JNIEnv *env, jbyteArray a, jsize start, jsize n,
                       const jbyte *p) {
  (void)env;
  assert(!pending);
  memcpy(((struct array *)a)->data + start, p, (size_t)n);
}

static jbyte *get_elements(JNIEnv *env, jbyteArray a, jboolean *copy) {
  jbyte *p = malloc((size_t)length(env, (jarray)a));
  assert(p);
  get_region(env, a, 0, length(env, (jarray)a), p);
  if (copy) {
    *copy = JNI_TRUE;
  }
  atomic_fetch_add(&fallback_gets, 1);
  return p;
}

static void release_elements(JNIEnv *env, jbyteArray a, jbyte *p, jint mode) {
  if (mode != JNI_ABORT) {
    set_region(env, a, 0, length(env, (jarray)a), p);
  }
  if (mode != JNI_COMMIT) {
    free(p);
  }
  atomic_fetch_add(&fallback_releases, 1);
}
static const struct JNINativeInterface api = {
    .GetArrayLength = length,
    .ExceptionCheck = exception,
    .ExceptionOccurred = occurred,
    .ExceptionClear = clear,
    .Throw = throw_it,
    .DeleteLocalRef = drop,
    .GetByteArrayRegion = get_region,
    .SetByteArrayRegion = set_region,
    .GetByteArrayElements = get_elements,
    .ReleaseByteArrayElements = release_elements,
};
static JNIEnv vm = &api;

static struct array make_array(jsize n) {
  struct array a = {n, calloc((size_t)n, 1)};
  assert(a.data);
  return a;
}

static struct gw_array_copy_stats stats(void) {
  struct gw_array_copy_stats result;
  fh_array_copy_snapshot(&result);
  return result;
}

struct release_arg {
  struct array *a;
  jbyte *p;
};

static void *release_thread(void *arg) {
  struct release_arg *r = arg;
  fh_release_byte_elements(&vm, (jbyteArray)r->a, r->p, 0);
  return NULL;
}

static void small_bytes(void) {
  struct array a = make_array(1025);
  unsigned before = fallback_gets;
  fh_array_copy_start(1, 0);
  a.length = 128;
  jbyte *p = fh_get_byte_elements(&vm, (jbyteArray)&a, NULL);
  assert(p && fallback_gets == before + 1);
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_ABORT);
  fh_array_copy_start(1, 1);
  a.length = 1025;
  p = fh_get_byte_elements(&vm, (jbyteArray)&a, NULL);
  assert(p && fallback_gets == before + 2);
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_ABORT);

  a.length = 1024;
  fail_region = 1;
  assert(!fh_get_byte_elements(&vm, (jbyteArray)&a, NULL));
  assert(pending && !stats().active);
  fail_region = 0;
  pending = NULL;

  unsigned old_locks = locks;
  jboolean copy = JNI_FALSE;
  p = fh_get_byte_elements(&vm, (jbyteArray)&a, &copy);
  assert(p && copy && fallback_gets == before + 2);
  p[1023] = 17;
  pending = (jthrowable)2;
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_COMMIT);
  assert(pending == (jthrowable)2 && a.data[1023] == 17);
  pending = NULL;
  p[1023] = 28;
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_ABORT);
  assert(a.data[1023] == 17 && locks == old_locks && !stats().active);

  struct array arrays[17];
  pthread_t threads[17];
  struct release_arg args[17];
  for (int i = 0; i < 17; i++) {
    arrays[i] = make_array(i + 1);
    jbyte *q = fh_get_byte_elements(&vm, (jbyteArray)&arrays[i], NULL);
    assert(q);
    for (int j = 0; j < i; j++) {
      assert(args[j].p != q);
    }
    q[i] = (jbyte)(i + 1);
    args[i] = (struct release_arg){&arrays[i], q};
  }
  assert(stats().active == 16 && fallback_gets == before + 3);
  fh_array_copy_finish();
  assert(stats().active == 16 && !stats().retained_bytes);
  for (int i = 0; i < 17; i++) {
    assert(!pthread_create(&threads[i], NULL, release_thread, &args[i]));
  }
  for (int i = 0; i < 17; i++) {
    assert(!pthread_join(threads[i], NULL));
    assert(arrays[i].data[i] == i + 1);
    free(arrays[i].data);
  }
  assert(!stats().active && fallback_gets == fallback_releases);
  free(a.data);
}

int main(void) {
  assert(fh_array_copy_policy(&vm, 0).cache);
  assert(!fh_array_copy_policy(&vm, 0).small_bytes);
  assert(fh_array_copy_policy(&vm, GW_HOST_ARRAY_COPY_CACHE).cache);
  assert(!fh_array_copy_policy(
              &vm, GW_HOST_ARRAY_COPY_CACHE | GW_HOST_DISABLE_ARRAY_COPY_CACHE)
              .cache);
  fh_array_copy_start(1, 1);
  struct array a = make_array(1048576);
  jboolean copy = JNI_FALSE;
  jbyte *p = fh_get_byte_elements(&vm, (jbyteArray)&a, &copy);
  assert(p && copy && !fallback_gets && stats().retained_bytes == 1048576);
  p[0] = 41;
  pending = (jthrowable)2;
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_COMMIT);
  assert(pending == (jthrowable)2 && a.data[0] == 41 && stats().active == 1);
  pending = NULL;
  jbyte *q = fh_get_byte_elements(&vm, (jbyteArray)&a, NULL);
  assert(q && q != p);
  p[0] = 19;
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_ABORT);
  assert(a.data[0] == 41);
  fh_release_byte_elements(&vm, (jbyteArray)&a, q, JNI_ABORT);
  fail_region = 1;
  assert(!fh_get_byte_elements(&vm, (jbyteArray)&a, NULL));
  fail_region = 0;
  pending = NULL;
  a.length--;
  unsigned previous_locks = locks;
  unsigned previous_checks = exception_checks;
  copy = JNI_FALSE;
  p = fh_get_byte_elements(&vm, (jbyteArray)&a, &copy);
  assert(p && copy && fallback_gets == 1 &&
         exception_checks == previous_checks);
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_ABORT);
  assert(locks == previous_locks);
  a.length = 0;
  pending = (jthrowable)2;
  assert(!fh_get_byte_elements(&vm, (jbyteArray)&a, NULL));
  assert(exception_checks == previous_checks + 1 && fallback_gets == 1 &&
         pending == (jthrowable)2);
  pending = NULL;
  free(a.data);
  fh_array_copy_finish();
  assert(!stats().retained_bytes);

  a = make_array(1048576);
  unsigned misses = (unsigned)stats().misses;
  unsigned fallbacks = (unsigned)stats().fallback;
  fail_cache_allocation = 1;
  p = fh_get_byte_elements(&vm, (jbyteArray)&a, NULL);
  struct gw_array_copy_stats failed_allocation = stats();
  assert(p && !fail_cache_allocation && !failed_allocation.active &&
         !failed_allocation.retained_bytes &&
         failed_allocation.misses == misses + 1 &&
         failed_allocation.fallback == fallbacks + 1);
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, JNI_ABORT);
  free(a.data);

  struct array arrays[12];
  struct release_arg args[12];
  pthread_t threads[12];
  unsigned before = fallback_gets;
  for (int i = 0; i < 12; ++i) {
    arrays[i] = make_array(1572864);
    args[i] = (struct release_arg){
        &arrays[i], fh_get_byte_elements(&vm, (jbyteArray)&arrays[i], NULL)};
    assert(args[i].p);
    for (int j = 0; j < i; ++j) {
      assert(args[i].p != args[j].p);
    }
    args[i].p[0] = 27;
  }
  assert(fallback_gets - before == 4 && stats().retained_bytes == 8u * 1572864);
  for (int i = 0; i < 12; ++i) {
    assert(!pthread_create(&threads[i], NULL, release_thread, &args[i]));
  }
  for (int i = 0; i < 12; ++i) {
    assert(!pthread_join(threads[i], NULL));
    assert(arrays[i].data[0] == 27);
    free(arrays[i].data);
  }
  fh_array_copy_finish();
  assert(!stats().retained_bytes);

  before = fallback_gets;
  for (int i = 0; i < 5; ++i) {
    arrays[i] = make_array(8 * 1048576);
    args[i] = (struct release_arg){
        &arrays[i], fh_get_byte_elements(&vm, (jbyteArray)&arrays[i], NULL)};
    assert(args[i].p);
  }
  assert(stats().retained_bytes == 32u * 1048576 &&
         fallback_gets - before == 1);
  for (int i = 0; i < 5; ++i) {
    release_thread(&args[i]);
    free(arrays[i].data);
  }
  fh_array_copy_finish();
  assert(!stats().retained_bytes && fallback_gets == fallback_releases);

  a = make_array(1048576);
  p = fh_get_byte_elements(&vm, (jbyteArray)&a, NULL);
  assert(p && stats().active == 1);
  fh_array_copy_finish();
  assert(stats().active == 1 && stats().retained_bytes == 1048576);
  p[0] = 57;
  fh_release_byte_elements(&vm, (jbyteArray)&a, p, 0);
  assert(a.data[0] == 57 && !stats().active);
  free(a.data);
  fh_array_copy_finish();
  assert(!stats().retained_bytes);
  small_bytes();
  puts(
      "ARRAY_CACHE_LIMITS result=PASS threshold=1048576 slots=8 "
      "budget=33554432");
}
