#define _GNU_SOURCE
#include "pointer_audit.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#if UINTPTR_MAX != UINT64_MAX
#error "pointer audit requires a 64-bit target"
#endif

/* These masks are for display only. Bits 48..55 can be address bits. */
#define LOW56 UINT64_C(0x00ffffffffffffff)
#define LOW48 UINT64_C(0x0000ffffffffffff)
#define GUARD 64u
#define CANARY 0xd7

struct record {
  uintptr_t raw, data;
  size_t capacity;
  uint64_t id;
  long owner;
  int live, active, published;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct record *records;
static size_t records_capacity;
static uint64_t next_id;

static long tid(void) {
  return (long)syscall(SYS_gettid);
}

static void log_pointer(const char *phase, const struct record *r,
                        uintptr_t expected, uintptr_t actual, size_t offset) {
  fprintf(stderr,
          "PTR_AUDIT phase=%s tid=%ld id=%" PRIu64
          " offset=%zu raw=0x%016" PRIxPTR " data=0x%016" PRIxPTR
          " expected=0x%016" PRIxPTR " actual=0x%016" PRIxPTR
          " tag8=0x%02" PRIxPTR " high16=0x%04" PRIxPTR " low56=0x%014" PRIxPTR
          " low48=0x%012" PRIxPTR "\n",
          phase, tid(), r->id, offset, r->raw, r->data, expected, actual,
          actual >> 56, actual >> 48, actual & LOW56, actual & LOW48);
  fflush(stderr);
}

static void fail(const char *phase, const struct record *r, uintptr_t expected,
                 uintptr_t actual, size_t offset) {
  log_pointer(phase, r, expected, actual, offset);
  abort(); /* This must not depend on NDEBUG. */
}

/* The registry is indexed by an opaque id, never by an untagged pointer. */
static struct record *lookup(jlong handle) {
  uint64_t id = (uint64_t)handle;
  if (!id || id > next_id) {
    struct record unknown = {.id = id};
    fail("invalid-id", &unknown, 0, 0, 0);
  }
  return &records[id - 1];
}

static void guards(const struct record *r, const char *phase) {
  const unsigned char *data = (const unsigned char *)r->data;
  for (size_t i = 0; i < GUARD; ++i) {
    if ((data - GUARD)[i] != CANARY || data[r->capacity + i] != CANARY) {
      fail(phase, r, r->data, r->data, i);
    }
  }
}

static void check(const struct record *r, const char *phase, uintptr_t actual,
                  size_t offset) {
  if (!r->live || offset > r->capacity || (r->data & LOW56) > LOW56 - offset) {
    fail(phase, r, r->data, actual, offset);
  }
  uintptr_t expected = r->data + offset;
  if ((actual >> 56) != (r->data >> 56) || actual != expected) {
    fail(phase, r, expected, actual, offset);
  }
  log_pointer(phase, r, expected, actual, offset);
}

jlong gw_audit_alloc(JNIEnv *env, jclass cls, jint capacity) {
  (void)env;
  (void)cls;
  if (capacity < 0 || (size_t)capacity > SIZE_MAX - 2 * GUARD) {
    abort();
  }
  unsigned char *raw = malloc((size_t)capacity + 2 * GUARD);
  if (!raw) {
    abort();
  }
  if (((uintptr_t)raw & LOW56) > LOW56 - ((size_t)capacity + 2 * GUARD)) {
    fprintf(
        stderr,
        "PTR_AUDIT phase=allocation-address-overflow tid=%ld raw=0x%016" PRIxPTR
        "\n",
        tid(), (uintptr_t)raw);
    abort();
  }
  unsigned char *data = raw + GUARD;
  memset(raw, CANARY, GUARD);
  memset(data + capacity, CANARY, GUARD);
  pthread_mutex_lock(&lock);
  if (next_id == INT64_MAX) {
    abort();
  }
  if (next_id == records_capacity) {
    size_t size = records_capacity ? records_capacity * 2 : 256;
    if (size < records_capacity || size > SIZE_MAX / sizeof *records) {
      abort();
    }
    struct record *grown = realloc(records, size * sizeof *records);
    if (!grown) {
      abort();
    }
    records = grown;
    records_capacity = size;
  }
  struct record *r = &records[next_id++];
  *r = (struct record){.raw = (uintptr_t)raw,
                       .data = (uintptr_t)data,
                       .capacity = (size_t)capacity,
                       .id = next_id,
                       .live = 1};
  check(r, "malloc", r->data, 0);
  uint64_t id = r->id;
  pthread_mutex_unlock(&lock);
  return (jlong)id;
}

jobject gw_audit_buffer(JNIEnv *env, jclass cls, jlong handle) {
  (void)cls;
  pthread_mutex_lock(&lock);
  struct record *r = lookup(handle);
  check(r, "new-direct-buffer", r->data, 0);
  uintptr_t data = r->data;
  jlong size = (jlong)r->capacity;
  pthread_mutex_unlock(&lock);
  jobject buffer = (*env)->NewDirectByteBuffer(env, (void *)data, size);
  if (buffer) {
    pthread_mutex_lock(&lock);
    r = lookup(handle);
    check(r, "publish-direct-buffer", data, 0);
    r->published = 1;
    pthread_mutex_unlock(&lock);
  }
  return buffer;
}

void gw_audit_check(JNIEnv *env, jclass cls, jlong handle, jobject buffer,
                    jint offset, jint length, jboolean before) {
  (void)cls;
  uintptr_t actual = (uintptr_t)(*env)->GetDirectBufferAddress(env, buffer);
  jlong capacity = (*env)->GetDirectBufferCapacity(env, buffer);
  pthread_mutex_lock(&lock);
  struct record *r = lookup(handle);
  /* Test slices start eight bytes into the tracked direct buffer. */
  if (offset < 0 || length < 0 || capacity < 0 || offset > capacity ||
      length > capacity - offset || r->capacity < 16 ||
      (uint64_t)capacity != r->capacity - 16) {
    fail("range", r, r->data + 8, actual, offset < 0 ? 0 : (size_t)offset);
  }
  const char *boundary = before ? "fixture-pre-jni" : "fixture-post-jni";
  uintptr_t expected_base = r->data + 8;
  if (!r->live || actual != expected_base ||
      (actual >> 56) != (r->data >> 56)) {
    fail(boundary, r, expected_base, actual, (size_t)offset);
  }
  log_pointer(boundary, r, expected_base, actual, (size_t)offset);
  if ((actual & LOW56) > LOW56 - (size_t)offset) {
    fail("offset-overflow", r, r->data, actual, (size_t)offset);
  }
  check(r, before ? "zstd-position-before" : "zstd-position-after",
        actual + (size_t)offset, 8 + (size_t)offset);
  guards(r, before ? "guard-before" : "guard-after");
  if (before) {
    if (r->active) {
      fail("premature-reentry", r, r->data, actual, offset);
    }
    r->active = 1;
    r->owner = tid();
  } else {
    if (!r->active || r->owner != tid()) {
      fail("unpaired-exit", r, r->data, actual, offset);
    }
    r->active = 0;
  }
  pthread_mutex_unlock(&lock);
}

void gw_audit_free(JNIEnv *env, jclass cls, jlong handle, jobject buffer) {
  (void)cls;
  uintptr_t actual =
      buffer ? (uintptr_t)(*env)->GetDirectBufferAddress(env, buffer) : 0;
  pthread_mutex_lock(&lock);
  struct record *r = lookup(handle);
  if (!r->live || r->active || (r->published && !buffer)) {
    fail("double-or-premature-free", r, r->data, actual, 0);
  }
  if (buffer) {
    check(r, "free-buffer", actual, 0);
  }
  guards(r, "guard-free");
  /* The exact pointer returned by malloc is the only pointer sent to free. */
  uintptr_t raw = r->raw;
  if ((raw >> 56) != (r->data >> 56) || raw + GUARD != r->data) {
    fail("free-tag", r, r->raw, raw, 0);
  }
  log_pointer("free", r, r->raw, raw, 0);
  r->live = 0;
  free((void *)raw);
  pthread_mutex_unlock(&lock);
}
