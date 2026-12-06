#ifndef GW_ID_INTERN_H
#define GW_ID_INTERN_H
#include <jni.h>
#include <stdint.h>
#include "jni_layout.h"

struct gw_id_metadata {
  jweak clazz;
  void *parameters;
};

struct gw_id_ops {
  jobject (*lookup)(JNIEnv *, void *, int, jclass, uint64_t *);
  int (*prepare)(JNIEnv *, const struct gw_jni_plan *, jclass,
                 struct gw_id_metadata *);
  int (*publish)(JNIEnv *, void *, int, jclass, uint64_t,
                 const struct gw_id_metadata *, jobject *);
  void (*discard)(JNIEnv *, struct gw_id_metadata *);
};

#pragma GCC visibility push(hidden)
jobject gw_id_intern(JNIEnv *, void *, int, const struct gw_jni_plan *, jclass,
                     const struct gw_id_ops *);
#pragma GCC visibility pop
#endif
