#ifndef GW_REGISTRATION_STORE_H
#define GW_REGISTRATION_STORE_H
#include <jni.h>
#include <stddef.h>
#include <stdint.h>

struct gw_slot_store;
struct binding;
struct fb_code_origin;

struct gw_registration_batch {
  struct fb_code_origin *origins;
  JNINativeMethod *methods;
  struct binding **bindings;
};

enum gw_registration_batch_status {
  GW_REGISTRATION_BATCH_OK,
  GW_REGISTRATION_BATCH_MEMORY,
  GW_REGISTRATION_BATCH_COUNT
};

struct gw_registration {
  uint64_t module;
  jweak clazz;
  int state;
};

enum gw_registration_code_refusal {
  GW_REGISTRATION_NO_OWNER,
  GW_REGISTRATION_PROVIDER_RETIRING,
};

struct gw_registration_code_ops {
  int (*discover)(void *, size_t, struct fb_code_origin *);
  int (*enter)(uint64_t);
  int (*leave)(uint64_t);
  jint (*publish)(void *, uint64_t);
  jint (*refuse)(void *, enum gw_registration_code_refusal);
};

struct gw_unbind_ops {
  jclass (*promote)(JNIEnv *, jweak);
  int (*pending)(JNIEnv *);
  int (*unbind)(JNIEnv *, jclass);
  void (*drop_local)(JNIEnv *, jclass);
  jweak (*finish)(uint64_t, int);
  void (*drop_weak)(JNIEnv *, jweak);
};

#pragma GCC visibility push(hidden)
/* All arrays share one allocation. Free origins to release the batch. */
int gw_registration_batch_allocate(jint, void *(*)(size_t, size_t),
                                   struct gw_registration_batch *);
jint gw_registration_with_code_scopes(void *, uint64_t, struct fb_code_origin *,
                                      size_t,
                                      const struct gw_registration_code_ops *);
uint64_t gw_registration_find(struct gw_slot_store *, JNIEnv *, jclass,
                              int (*)(JNIEnv *, jweak, jclass));
uint64_t gw_registration_insert(struct gw_slot_store *, uint64_t, jweak, int);
int gw_registration_update(struct gw_registration *, uint64_t);
int gw_registration_claim(struct gw_registration *);
jweak gw_registration_publish(struct gw_slot_store *, uint64_t, int);
jweak gw_registration_finish(struct gw_slot_store *, uint64_t, int);
int gw_registration_unbind(JNIEnv *, uint64_t, jweak, jclass,
                           const struct gw_unbind_ops *);
#pragma GCC visibility pop
#endif
