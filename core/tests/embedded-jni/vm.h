#ifndef GW_SNAPPY_EMBEDDED_VM_H
#define GW_SNAPPY_EMBEDDED_VM_H
#include <jni.h>

/* One disposable app process. Start on a new bionic pthread detached from ART.
 * Install and restore use HotSpot JNIEnv pointers owned by the calling thread.
 * Join the worker and complete native library unloading before restore. */
int embedded_vm_start(JavaVM *art_vm, JavaVM **hotspot, JNIEnv **env,
                      int interpreted);
int embedded_vm_install(JNIEnv *env);
int embedded_vm_restore(JNIEnv *env, const char *unload_key);
#endif
