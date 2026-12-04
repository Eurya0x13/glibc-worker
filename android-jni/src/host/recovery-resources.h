#ifndef GW_JNI_RECOVERY_RESOURCES_H
#define GW_JNI_RECOVERY_RESOURCES_H
#include <jni.h>
#include <stddef.h>

struct gw_jni_recovery_resource;

struct gw_jni_recovery_resources {
  JNIEnv *env;
  struct gw_jni_recovery_resource *entries;
  size_t count, capacity;
};

/* The owning JNI thread acquires and releases these resources. On unwind,
 * drain in reverse acquisition order before returning across the JNI frame. */
jint gw_jni_recovery_push_frame(struct gw_jni_recovery_resources *, jint);
jobject gw_jni_recovery_pop_frame(struct gw_jni_recovery_resources *, jobject);
jint gw_jni_recovery_enter_monitor(struct gw_jni_recovery_resources *, jobject);
jint gw_jni_recovery_exit_monitor(struct gw_jni_recovery_resources *, jobject);
jbyte *gw_jni_recovery_get_bytes(struct gw_jni_recovery_resources *, jbyteArray,
                                 jboolean *);
void gw_jni_recovery_release_bytes(struct gw_jni_recovery_resources *,
                                   jbyteArray, jbyte *, jint);
int gw_jni_recovery_release_all(struct gw_jni_recovery_resources *);
#endif
