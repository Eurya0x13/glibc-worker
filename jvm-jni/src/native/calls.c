#include "adapter_internal.h"
#include "dlopen_backend.h"
#include "internal/jni_bytes.h"
#include <stdio.h>

/* Turns a loader error into UnsatisfiedLinkError, the exception HotSpot
 * raises from these natives; a pending exception always wins. */
void gw_jvm_throw(JNIEnv *env, const struct gw_loader_error *error) {
  if ((*env)->ExceptionCheck(env)) {
    return;
  }

  const char *message =
      error->message[0] ? error->message : "Guest operation failed";
  jbyteArray bytes = gw_jni_new_bytes(env, message);
  if (!bytes) {
    return;
  }

  jthrowable failure = (jthrowable)(*env)->CallStaticObjectMethod(
      env, gw_jvm.helper, gw_jvm.load_error, bytes);
  (*env)->DeleteLocalRef(env, bytes);
  if (!(*env)->ExceptionCheck(env) && failure) {
    (*env)->Throw(env, failure);
    (*env)->DeleteLocalRef(env, failure);
  }
}

static int retire_owned(JNIEnv *env, uint64_t id,
                        struct gw_loader_error *error) {
  if (gw_jvm.backend->struct_size >= sizeof *gw_jvm.backend &&
      gw_jvm.backend->retire) {
    return gw_jvm.backend->retire(env, id, error);
  }
  return gw_jvm.backend->close(env, id, error);
}

/* Undoes an open whose Java-side publish failed. Retire the image and
 * re-raise the original exception after clearing secondary failures. */
static void rollback_open(JNIEnv *env, uint64_t id) {
  jthrowable cause = (*env)->ExceptionOccurred(env);
  if (cause) {
    (*env)->ExceptionClear(env);
  }

  (*env)->CallStaticVoidMethod(env, gw_jvm.helper, gw_jvm.forget, (jlong)id);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
  }

  struct gw_loader_error error = {0};
  if (retire_owned(env, id, &error) != GW_OK) {
    fprintf(stderr,
            "JVM_JNI rollback_close_failed handle=%llx "
            "process_disposal_required=1\n",
            (unsigned long long)id);
  }

  if (cause) {
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionClear(env);
    }
    (*env)->Throw(env, cause);
    (*env)->DeleteLocalRef(env, cause);
  }
}

/* Commits an accepted load into the impl object. The owner class is
 * remembered first (signature lookups need it), then handle, jniVersion
 * and, in the 8-9 layout, loaded are written. Any JNI failure returns 0
 * and the caller rolls the whole load back. */
static int publish_library(JNIEnv *env, jobject impl,
                           const struct gw_loader_library *library) {
  jobject from = (*env)->GetObjectField(env, impl, gw_jvm.from);
  if ((*env)->ExceptionCheck(env)) {
    return 0;
  }

  (*env)->CallStaticVoidMethod(env, gw_jvm.helper, gw_jvm.remember,
                               (jlong)library->handle, from);
  if (from) {
    (*env)->DeleteLocalRef(env, from);
  }
  if ((*env)->ExceptionCheck(env)) {
    return 0;
  }

  (*env)->SetLongField(env, impl, gw_jvm.handle, (jlong)library->handle);
  (*env)->SetIntField(env, impl, gw_jvm.version, library->jni_version);
  if (gw_jvm.shape->has_loaded_field) {
    (*env)->SetBooleanField(env, impl, gw_jvm.loaded, JNI_TRUE);
  }

  return !(*env)->ExceptionCheck(env);
}

/* Loads through the Guest backend with GW_OPEN_AUTO: unmarked host images
 * return GW_PASS for the caller's original path. A publish failure rolls
 * the backend load back. */
int gw_jvm_open(JNIEnv *env, jobject impl, jstring name, int throw_if_fail) {
  jbyteArray bytes = (jbyteArray)(*env)->CallStaticObjectMethod(
      env, gw_jvm.helper, gw_jvm.encode_path, name);
  if ((*env)->ExceptionCheck(env) || !bytes) {
    return GW_ERROR;
  }

  char path[GW_LOADER_PATH];
  struct gw_loader_error error = {0};
  bool valid = gw_jni_read_path(env, bytes, path, sizeof path);
  (*env)->DeleteLocalRef(env, bytes);
  if (!valid) {
    gw_dlopen_fail(&error, GW_E_ARGUMENT, "Invalid native library path");
    gw_jvm_throw(env, &error);
    return GW_ERROR;
  }

  struct gw_loader_library library = {0};
  int rc = gw_jvm.backend->open(env, path, GW_OPEN_AUTO, &library, &error);
  if (rc == GW_OK) {
    printf(
        "LOAD_PROXY operation=load target=glibc handle=%llx version=%x "
        "path=%s\n",
        (unsigned long long)library.handle, library.jni_version, path);
  }

  if (rc == GW_OK && !publish_library(env, impl, &library)) {
    rollback_open(env, library.handle);
    return GW_ERROR;
  }

  /* throwIfFail controls loader-not-found, not JNI_OnLoad/version rejection. */
  if (rc != GW_OK && rc != GW_PASS &&
      (throw_if_fail || error.code != GW_E_LOAD)) {
    gw_jvm_throw(env, &error);
  }

  return rc;
}

/* GW_PASS selects the original VM unload. On GW_OK the backend has either
 * closed the image or taken ownership of the one-shot unload notification. */
int gw_jvm_close(JNIEnv *env, uint64_t id) {
  struct gw_loader_error error = {0};
  int rc = retire_owned(env, id, &error);

  if (rc == GW_OK) {
    (*env)->CallStaticVoidMethod(env, gw_jvm.helper, gw_jvm.forget, (jlong)id);
    if ((*env)->ExceptionCheck(env)) {
      return GW_ERROR;
    }
  } else if (rc != GW_PASS) {
    gw_jvm_throw(env, &error);
  }

  return rc;
}

/* Resolves one export through the backend. Symbol and full descriptor are
 * both required: short JNI names do not encode parameter types. Only hard
 * errors throw; a missing symbol yields NULL like dlsym. */
static void *resolve_entry(JNIEnv *env, uint64_t id, jstring name,
                           jstring descriptor) {
  const char *symbol = (*env)->GetStringUTFChars(env, name, NULL);
  const char *signature =
      symbol ? (*env)->GetStringUTFChars(env, descriptor, NULL) : NULL;
  void *entry = NULL;
  struct gw_loader_error error = {0};
  int rc = GW_ERROR;

  if (signature) {
    rc = gw_jvm.backend->find(env, id, symbol, signature, &entry, &error);
    (*env)->ReleaseStringUTFChars(env, descriptor, signature);
  }
  if (symbol) {
    (*env)->ReleaseStringUTFChars(env, name, symbol);
  }

  if (rc == GW_ERROR) {
    gw_jvm_throw(env, &error);
  }

  return rc == GW_OK ? entry : NULL;
}

/* findEntry0 for Guest handles. A module that is not LIVE raises instead
 * of returning a dead address; the descriptor is reflected from the
 * remembered owner class, then the backend resolves the entry. */
jlong gw_jvm_find(JNIEnv *env, uint64_t id, jstring name) {
  if (gw_jvm.backend->module_state(id) != GW_MODULE_LIVE) {
    struct gw_loader_error error = {GW_E_HANDLE,
                                    "Guest library is stale or closing"};
    gw_jvm_throw(env, &error);
    return 0;
  }

  jstring descriptor = (*env)->CallStaticObjectMethod(
      env, gw_jvm.helper, gw_jvm.signature, name, (jlong)id);
  if ((*env)->ExceptionCheck(env) || !descriptor) {
    return 0;
  }

  void *entry = resolve_entry(env, id, name, descriptor);
  (*env)->DeleteLocalRef(env, descriptor);

  return (jlong)(uintptr_t)entry;
}
