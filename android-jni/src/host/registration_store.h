#ifndef GW_REGISTRATION_STORE_H
#define GW_REGISTRATION_STORE_H
#include <jni.h>
#include <stdint.h>

struct gw_slot_store;

struct gw_registration {
  uint64_t module;
  jweak clazz;
  int state;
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
