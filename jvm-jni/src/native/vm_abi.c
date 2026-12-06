#define _GNU_SOURCE
#include "adapter_internal.h"
#include "internal/jni_bytes.h"
#include <dlfcn.h>
#include <sys/stat.h>

const struct gw_loader_api_v1 *gw_jvm_query_backend(void) {
  return gw_loader_query(GW_LOADER_ABI_V1,
                         offsetof(struct gw_loader_api_v1, retire));
}

void *gw_jvm_pin_resident(const char *path) {
  return dlopen(path, RTLD_NOW | RTLD_NOLOAD);
}

void gw_jvm_unpin_resident(void *image) {
  dlclose(image);
}

/* Keep native calls to libjava and libjvm using their actual calling
 * convention. The Zig lifecycle owns the artifact digest decision. */
const char *gw_jvm_selected_vm_image(JNIEnv *env, void *libjava) {
  JavaVM *selected = NULL, *listed = NULL;
  if ((*env)->GetJavaVM(env, &selected) != JNI_OK || !selected) {
    return NULL;
  }

  jint (*enumerate)(JavaVM **, jsize, jsize *) =
      (void *)dlsym(libjava, "JNI_GetCreatedJavaVMs");
  Dl_info source = {0}, target = {0};
  if (!enumerate || !dladdr((void *)enumerate, &source) ||
      !dladdr((void *)(*selected)->GetEnv, &target) ||
      source.dli_fbase != target.dli_fbase) {
    return NULL;
  }

  jsize count = 0;
  return enumerate(&listed, 1, &count) == JNI_OK && count == 1 &&
                 listed == selected
             ? source.dli_fname
             : NULL;
}

int gw_jvm_identify_image(const char *path, struct gw_jvm_image_identity *out) {
  struct stat identity;
  if (stat(path, &identity)) {
    return 0;
  }

  *out = (struct gw_jvm_image_identity){.device = identity.st_dev,
                                        .inode = identity.st_ino};
  return 1;
}

void *gw_jvm_original(void *libjava, const char *symbol,
                      const struct gw_jvm_image_identity *expected) {
  void *entry = dlsym(libjava, symbol);
  Dl_info origin = {0};
  struct gw_jvm_image_identity actual;
  if (!entry || !dladdr(entry, &origin) || !origin.dli_fname ||
      !gw_jvm_identify_image(origin.dli_fname, &actual) ||
      actual.device != expected->device || actual.inode != expected->inode) {
    return NULL;
  }
  return entry;
}

jclass gw_jvm_get_class(JNIEnv *env, const char *name) {
  return (*env)->FindClass(env, name);
}

jclass gw_jvm_pin_class(JNIEnv *env, const char *name) {
  jclass local = (*env)->FindClass(env, name);
  if (!local) {
    return NULL;
  }

  jclass pinned = (*env)->NewGlobalRef(env, local);
  (*env)->DeleteLocalRef(env, local);
  return pinned;
}

void gw_jvm_drop_local_class(JNIEnv *env, jclass cls) {
  (*env)->DeleteLocalRef(env, cls);
}

void gw_jvm_drop_global_class(JNIEnv *env, jclass cls) {
  (*env)->DeleteGlobalRef(env, cls);
}

jfieldID gw_jvm_field(JNIEnv *env, jclass cls, const char *name,
                      const char *signature) {
  return (*env)->GetFieldID(env, cls, name, signature);
}

jmethodID gw_jvm_method(JNIEnv *env, jclass cls, const char *name,
                        const char *signature, int is_static) {
  return is_static ? (*env)->GetStaticMethodID(env, cls, name, signature)
                   : (*env)->GetMethodID(env, cls, name, signature);
}

int gw_jvm_check_digest(JNIEnv *env, jclass helper, jmethodID verify,
                        const char *path, const char *expected) {
  jbyteArray file = gw_jni_new_bytes(env, path);
  if (!file) {
    return 0;
  }

  jstring digest = (*env)->NewStringUTF(env, expected);
  jboolean matches = JNI_FALSE;
  if (digest) {
    matches =
        (*env)->CallStaticBooleanMethod(env, helper, verify, file, digest);
    (*env)->DeleteLocalRef(env, digest);
  }

  (*env)->DeleteLocalRef(env, file);
  return !(*env)->ExceptionCheck(env) && matches;
}

int gw_jvm_register_hook(JNIEnv *env, jclass cls,
                         const struct gw_jvm_hook_shape *shape, void *entry) {
  JNINativeMethod method = {(char *)shape->name, (char *)shape->descriptor,
                            entry};
  return (*env)->RegisterNatives(env, cls, &method, 1);
}

jthrowable gw_jvm_capture_exception(JNIEnv *env) {
  jthrowable cause = (*env)->ExceptionOccurred(env);
  if (cause) {
    (*env)->ExceptionClear(env);
  }
  return cause;
}

int gw_jvm_has_exception(JNIEnv *env) {
  return (*env)->ExceptionCheck(env) != JNI_FALSE;
}

void gw_jvm_clear_exception(JNIEnv *env) {
  (*env)->ExceptionClear(env);
}

void gw_jvm_rethrow(JNIEnv *env, jthrowable cause) {
  (*env)->Throw(env, cause);
  (*env)->DeleteLocalRef(env, cause);
}
