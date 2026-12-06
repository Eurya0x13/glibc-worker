/* Test-only instrumentation for zstd-jni 1.5.7-4 streaming JNI paths. */
#ifndef ZSTD_JNI_AUDIT_H
#define ZSTD_JNI_AUDIT_H
#if !defined(DEBUG) || !defined(GW_ZSTD_JNI_AUDIT)
#error "zstd_jni_audit.h requires DEBUG and GW_ZSTD_JNI_AUDIT"
#endif
#include <jni.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#define ZJ_GUARD 64u
#define ZJ_CANARY 0xadu

struct zj_pin {
  jarray array;
  void *address;
  void *released_address;
  jarray released_array;
  void *requested_address;
  jarray requested_array;
  unsigned char *allocation, *work;
  jsize length;
  jboolean copy;
  jint mode;
  int acquired, released;
};

struct zj_trace {
  const char *operation;
  long tid;
  uint64_t call;
  struct zj_pin dst, src;
  ZSTD_outBuffer before_out, after_out;
  ZSTD_inBuffer before_in, after_in;
  size_t result;
  int pins, called, invalid, guarded_copy;
};

static uint64_t zj_counter;
static void zj_emit_critical(struct zj_trace *t);

static void zj_line(const char *path, const char *operation, const char *role,
                    long tid, uint64_t call, uintptr_t ref, uintptr_t pinned,
                    uintptr_t before, uintptr_t after, uintptr_t released,
                    uintptr_t released_ref, uintptr_t requested,
                    uintptr_t requested_ref, uintptr_t guard_allocation,
                    int guarded_copy, size_t limit, size_t pos,
                    size_t after_pos, long length, int copy, int mode,
                    int called, int invalid) {
  char line[1024];
  uintptr_t effective = before + pos;
  int n = snprintf(
      line, sizeof line,
      "ZSTD_JNI_AUDIT path=%s op=%s role=%s tid=%ld call=%" PRIu64
      " ref=0x%016" PRIxPTR " pinned=0x%016" PRIxPTR " before=0x%016" PRIxPTR
      " effective=0x%016" PRIxPTR " after=0x%016" PRIxPTR
      " released=0x%016" PRIxPTR " released_ref=0x%016" PRIxPTR
      " tag8=0x%02" PRIxPTR " requested=0x%016" PRIxPTR
      " requested_ref=0x%016" PRIxPTR " guard_allocation=0x%016" PRIxPTR
      " guarded_copy=%d"
      " high16=0x%04" PRIxPTR " low56=0x%014" PRIxPTR " low48=0x%012" PRIxPTR
      " limit=%zu pos=%zu after_pos=%zu"
      " length=%ld copy=%d mode=%d called=%d invalid=%d\n",
      path, operation, role, tid, call, ref, pinned, before, effective, after,
      released, released_ref, before >> 56, requested, requested_ref,
      guard_allocation, guarded_copy, before >> 48,
      before & UINT64_C(0x00ffffffffffffff),
      before & UINT64_C(0x0000ffffffffffff), limit, pos, after_pos, length,
      copy, mode, called, invalid);
  if (n <= 0 || (size_t)n >= sizeof line || write(2, line, (size_t)n) != n) {
    abort();
  }
}

/* Called before any critical pin. GetArrayLength is never called while pinned.
 */
static struct zj_trace zj_init(JNIEnv *env, const char *operation, jarray dst,
                               jarray src) {
  struct zj_trace t = {0};
  t.operation = operation;
  t.tid = (long)syscall(SYS_gettid);
  t.call = __atomic_fetch_add(&zj_counter, 1, __ATOMIC_RELAXED);
  t.dst.array = dst;
  t.src.array = src;
  t.dst.mode = t.src.mode = -1;
  t.dst.length = dst ? (*env)->GetArrayLength(env, dst) : 0;
  t.src.length = src ? (*env)->GetArrayLength(env, src) : 0;
  const char *mode = getenv("GW_ZSTD_JNI_GUARDED_COPY");
  t.guarded_copy = mode && !strcmp(mode, "1");
  if (t.guarded_copy) {
    struct zj_pin *pins[] = {&t.dst, &t.src};
    for (int i = 0; i < 2; ++i) {
      struct zj_pin *p = pins[i];
      if (!p->array) {
        continue;
      }
      if (p->length < 0 || (size_t)p->length > SIZE_MAX - 2 * ZJ_GUARD) {
        abort();
      }
      p->allocation = malloc((size_t)p->length + 2 * ZJ_GUARD);
      if (!p->allocation) {
        abort();
      }
      p->work = p->allocation + ZJ_GUARD;
      memset(p->allocation, ZJ_CANARY, ZJ_GUARD);
      memset(p->work + p->length, ZJ_CANARY, ZJ_GUARD);
    }
  }
  return t;
}

/* Between the first pin and final release these helpers only touch stack data
   and perform the same JNI pin/release calls as the original implementation.
   In particular there is no logging, locking, allocation or JNI length query.
 */
static void *zj_pin(struct zj_trace *t, JNIEnv *env, struct zj_pin *p) {
  p->copy = JNI_FALSE;
  p->address = (*env)->GetPrimitiveArrayCritical(env, p->array, &p->copy);
  if (p->address) {
    p->acquired = 1;
    ++t->pins;
    if (t->guarded_copy) {
      memcpy(p->work, p->address, (size_t)p->length);
    } else {
      p->work = p->address;
    }
  } else if (!t->pins) {
    zj_emit_critical(t);
  }
  return p->address;
}

static void zj_guards(struct zj_trace *t) {
  if (!t->guarded_copy) {
    return;
  }
  struct zj_pin *pins[] = {&t->dst, &t->src};
  for (int i = 0; i < 2; ++i) {
    struct zj_pin *p = pins[i];
    if (!p->acquired) {
      continue;
    }
    for (size_t j = 0; j < ZJ_GUARD; ++j) {
      if (p->allocation[j] != ZJ_CANARY ||
          p->work[p->length + j] != ZJ_CANARY) {
        t->invalid = 1;
      }
    }
  }
}

static void zj_before(struct zj_trace *t, const ZSTD_outBuffer *out,
                      const ZSTD_inBuffer *in) {
  t->called = 1;
  t->before_out = *out;
  t->before_in = *in;
  zj_guards(t);
  if (out->dst != t->dst.work || out->pos > out->size ||
      out->size > (size_t)t->dst.length ||
      (t->src.array && (in->src != t->src.work || in->pos > in->size ||
                        in->size > (size_t)t->src.length)) ||
      out->pos > UINT64_C(0x00ffffffffffffff) ||
      (((uintptr_t)out->dst & UINT64_C(0x00ffffffffffffff)) >
       UINT64_C(0x00ffffffffffffff) - out->pos) ||
      (t->src.array && (in->pos > UINT64_C(0x00ffffffffffffff) ||
                        (((uintptr_t)in->src & UINT64_C(0x00ffffffffffffff)) >
                         UINT64_C(0x00ffffffffffffff) - in->pos)))) {
    t->invalid = 1;
  }
}

static void zj_after(struct zj_trace *t, const ZSTD_outBuffer *out,
                     const ZSTD_inBuffer *in, size_t result) {
  t->after_out = *out;
  t->after_in = *in;
  t->result = result;
  if (out->dst != t->before_out.dst || in->src != t->before_in.src ||
      out->pos > out->size || in->pos > in->size) {
    t->invalid = 1;
  }
  if (t->guarded_copy) {
    zj_guards(t);
    if (!t->invalid) {
      memcpy(t->dst.address, t->dst.work, (size_t)t->dst.length);
    }
  }
}

static void zj_emit_critical(struct zj_trace *t) {
  struct zj_pin *pins[] = {&t->dst, &t->src};
  for (int i = 0; i < 2; ++i) {
    struct zj_pin *p = pins[i];
    if (!p->array) {
      continue;
    }
    uintptr_t before = (uintptr_t)(i ? t->before_in.src : t->before_out.dst);
    uintptr_t after = (uintptr_t)(i ? t->after_in.src : t->after_out.dst);
    size_t size = i ? t->before_in.size : t->before_out.size;
    size_t pos = i ? t->before_in.pos : t->before_out.pos;
    size_t after_pos = i ? t->after_in.pos : t->after_out.pos;
    if (p->acquired &&
        (!p->released || p->released_array != p->array ||
         p->released_address != p->address || p->requested_array != p->array ||
         p->requested_address != p->address ||
         (t->called && (before != (uintptr_t)p->work || after != before)))) {
      t->invalid = 1;
    }
    zj_line("critical", t->operation, i ? "src" : "dst", t->tid, t->call,
            (uintptr_t)p->array, (uintptr_t)p->address, before, after,
            (uintptr_t)p->released_address, (uintptr_t)p->released_array,
            (uintptr_t)p->requested_address, (uintptr_t)p->requested_array,
            (uintptr_t)p->allocation, t->guarded_copy, size, pos, after_pos,
            p->length, p->copy, p->mode, t->called, t->invalid);
  }
  free(t->dst.allocation);
  free(t->src.allocation);
  if (t->invalid) {
    abort();
  }
}

static void zj_unpin(struct zj_trace *t, JNIEnv *env, struct zj_pin *p,
                     jarray array, void *address, jint mode) {
  if (!p->acquired || t->pins <= 0) {
    t->invalid = 1;
    return;
  }
  p->requested_array = array;
  p->requested_address = address;
  p->released_array = p->array;
  p->released_address = p->address;
  p->mode = mode;
  p->released = 1;
  if (array != p->array || address != p->address) {
    t->invalid = 1;
  }
  (*env)->ReleasePrimitiveArrayCritical(env, p->array, p->address, mode);
  if (--t->pins == 0) {
    zj_emit_critical(t);
  }
}

static void zj_direct(const char *operation, const char *role, uint64_t call,
                      jobject ref, uintptr_t before, uintptr_t after,
                      jlong capacity, size_t limit, size_t pos,
                      size_t after_pos) {
  int invalid = !before || before != after || capacity < 0 ||
                limit > (size_t)capacity || pos > limit || after_pos > limit ||
                (before & UINT64_C(0x00ffffffffffffff)) >
                    UINT64_C(0x00ffffffffffffff) - pos;
  zj_line("direct", operation, role, (long)syscall(SYS_gettid), call,
          (uintptr_t)ref, before, before, after, 0, 0, 0, 0, 0, 0, limit, pos,
          after_pos, (long)capacity, -1, -1, 1, invalid);
  if (invalid) {
    abort();
  }
}
#endif
