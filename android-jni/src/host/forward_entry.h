#ifndef GW_FORWARD_ENTRY_H
#define GW_FORWARD_ENTRY_H
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <jni.h>

/* A full ARM64 entry copies whole JNI slots below the suspended Guest SP.
   Leave 16 KiB for the callee and nested callbacks before the guard page.
   This is an admission margin, not a bound on arbitrary native code. */
static inline uintptr_t gw_arm64_argument_sp(uintptr_t low, uintptr_t high,
                                             uintptr_t top, uint8_t words) {
  size_t area = (words * sizeof(uint64_t) + 15) & ~(size_t)15;
  if (!words || (top & 15) || top > high || top < low ||
      top - low < area + 16 * 1024)
    return 0;
  return top - area;
}

/* Disjoint Host and Guest stacks. Fixed-size copies let Clang use paired
   Q registers. Keep long argument lists on libc's bulk copy path and
   never read the padding used to align the outgoing SP. */
static inline void gw_arm64_copy_arguments(void *out, const void *in,
                                           uint8_t words) {
  unsigned char *dst = out;
  const unsigned char *src = in;
  if (words > 16) {
    memcpy(dst, src, words * sizeof(uint64_t));
    return;
  }
  while (words >= 4) {
    memcpy(dst, src, 32);
    dst += 32;
    src += 32;
    words -= 4;
  }
  if (words & 2) {
    memcpy(dst, src, 16);
    dst += 16;
    src += 16;
  }
  if (words & 1) memcpy(dst, src, 8);
}

struct gw_forward_frame {
  void *context;
  uint64_t *module;
  int *depth, *marshal_error;
  int *entry_depth, *entry_pushed;
  int lazy_frame;
};

struct gw_forward_entry_ops {
  int (*scope_enter)(uint64_t);
  int (*scope_leave)(uint64_t);
  int (*push)(JNIEnv *, struct gw_forward_frame *);
  void (*invoke)(void *, void *, void **, void *, jvalue *);
  void (*pop)(void *, void *, int, jvalue *, void *);
};

struct gw_binding_guard {
  void *node;
  uint32_t index;
  int used_fallback;
};

#pragma GCC visibility push(hidden)
int gw_host_forward_entry(_Atomic int *, uint64_t, uint64_t, JNIEnv *, void *,
                          void **, void *, void *,
                          const struct gw_forward_entry_ops *);
int gw_host_binding_in_use(const void *);
void gw_host_binding_guard_enter(const void *, _Atomic int *,
                                 struct gw_binding_guard *);
void gw_host_binding_guard_enter_cached(const void *, _Atomic int *,
                                        struct gw_binding_guard *, void **);
void gw_host_binding_guard_leave(const struct gw_binding_guard *,
                                 _Atomic int *);
extern _Atomic uint8_t gw_binding_membarrier_state;
#pragma GCC visibility pop

/* Same node scanned by bindingInUse and released by the pthread destructor.
   Only its owner pushes/pops. First use and stack overflow stay in Zig. */
struct gw_binding_thread {
  _Alignas(64) _Atomic _Bool in_use;
  _Atomic uint32_t depth;
  _Atomic uintptr_t stack[16];
};

_Static_assert(offsetof(struct gw_binding_thread, depth) == 4 &&
                   offsetof(struct gw_binding_thread, stack) == 8 &&
                   _Alignof(struct gw_binding_thread) == 64 &&
                   sizeof(struct gw_binding_thread) == 192,
               "binding thread publication Zig ABI");

static inline int gw_binding_barrier_ready(void) {
  return atomic_load_explicit(&gw_binding_membarrier_state,
                              memory_order_relaxed) == 2;
}

static inline void gw_binding_enter_fast(const void *binding,
                                         _Atomic int *active,
                                         struct gw_binding_guard *guard,
                                         void **cache) {
  struct gw_binding_thread *node = *cache;
  if (__builtin_expect(!node || !gw_binding_barrier_ready(), 0)) {
    gw_host_binding_guard_enter_cached(binding, active, guard, cache);
    return;
  }
  uint32_t depth = atomic_load_explicit(&node->depth, memory_order_relaxed);
  if (depth) {
    /* The enclosing synchronous call keeps this same binding published.
       Module and provider admission must still run for each invocation. */
    if (atomic_load_explicit(&node->stack[depth - 1], memory_order_relaxed) ==
        (uintptr_t)binding) {
      *guard = (struct gw_binding_guard){0};
      return;
    }
    if (depth == sizeof node->stack / sizeof node->stack[0]) {
      gw_host_binding_guard_enter_cached(binding, active, guard, cache);
      return;
    }
  }
  atomic_store_explicit(&node->stack[depth], (uintptr_t)binding,
                        memory_order_relaxed);
  atomic_store_explicit(&node->depth, depth + 1, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst);
  *guard = (struct gw_binding_guard){.node = node, .index = depth};
}

static inline void gw_binding_leave_fast(const struct gw_binding_guard *guard,
                                         _Atomic int *active) {
  struct gw_binding_thread *node = guard->node;
  if (!node && !guard->used_fallback) return;
  if (__builtin_expect(!node || !gw_binding_barrier_ready(), 0)) {
    gw_host_binding_guard_leave(guard, active);
    return;
  }
  atomic_signal_fence(memory_order_seq_cst);
  atomic_store_explicit(&node->depth, guard->index, memory_order_relaxed);
  atomic_store_explicit(&node->stack[guard->index], 0, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst);
}
#endif
