#ifndef GW_FORWARD_ENTRY_H
#define GW_FORWARD_ENTRY_H
#include <stdatomic.h>
#include <stdint.h>
#include <jni.h>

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
#pragma GCC visibility pop
#endif
