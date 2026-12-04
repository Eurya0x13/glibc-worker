#define _GNU_SOURCE
#include "vm.h"
#include "jre-adapter-profile.h"
#include "jre-layout.h"
#include "jvm_adapter.h"
#include "vm-start.h"
#include <android/log.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define REPORT(...) \
  __android_log_print(ANDROID_LOG_INFO, "GWSnappyVM", __VA_ARGS__)

_Static_assert((JRE_EXPECTED_MAJOR == 8 &&
                GW_JVM_PROFILE_FAMILY == GW_JVM_CLASSLOADER_8) ||
                   (JRE_EXPECTED_MAJOR == 17 &&
                    (GW_JVM_PROFILE_FAMILY == GW_JVM_NATIVE_LIBRARIES_15 ||
                     GW_JVM_PROFILE_FAMILY == GW_JVM_NATIVE_LIBRARIES_18)) ||
                   ((JRE_EXPECTED_MAJOR == 21 || JRE_EXPECTED_MAJOR == 25) &&
                    GW_JVM_PROFILE_FAMILY == GW_JVM_NATIVE_LIBRARIES_19),
               "This fixture selects a reviewed Java load and unload ABI");
static const struct gw_jvm_profile_v2 profile = {
    .abi_version = GW_JVM_PROFILE_ABI_V2,
    .struct_size = sizeof profile,
    .family = GW_JVM_PROFILE_FAMILY,
    .name = GW_JVM_PROFILE_NAME,
    .libjava_sha256 = GW_JVM_LIBJAVA_SHA256,
    .libjvm_sha256 = GW_JVM_LIBJVM_SHA256};

/* Publication to the separate cleanup carrier is ordered by the launcher
 * joining the creator. The VM stays alive through native library unload. */
static JavaVM *started;

int embedded_vm_start(JavaVM *art_vm, JavaVM **hotspot, JNIEnv **env,
                      int interpreted) {
  const char *path = getenv("GW_SNAPPY_LIBDIR");
  if (!art_vm || !hotspot || !env || started || !path || path[0] != '/') {
    return EINVAL;
  }
  *hotspot = NULL;
  *env = NULL;
  void *art_env = NULL;
  if ((*art_vm)->GetEnv(art_vm, &art_env, JNI_VERSION_1_6) != JNI_EDETACHED) {
    return EBUSY;
  }
  if (strcmp(profile.name, JRE_ARTIFACT_ID) ||
      strcmp(profile.libjvm_sha256, JRE_LIBJVM_SHA256)) {
    return EINVAL;
  }

  enum domain_vm_mode mode = VM_CHECK_JNI_EMBEDDED;
  if (interpreted) {
    mode = VM_CHECK_JNI_INTERPRETED;
  } else if (GW_SNAPPY_JIT_STRESS) {
    mode = VM_CHECK_JNI_REDUCED_SIGNALS;
  }
  if (domain_vm_start_with_paths(hotspot, env, mode, path,
                                 getenv("GW_SNAPPY_TMPDIR")) ||
      !*hotspot || !*env || *hotspot == art_vm) {
    return EPROTO;
  }
  JavaVM *owner = NULL;
  if ((**env)->GetJavaVM(*env, &owner) != JNI_OK || owner != *hotspot) {
    return EXDEV;
  }

  void *allocation = malloc(128);
  if (!allocation) {
    return ENOMEM;
  }
  int heap_tag = (uintptr_t)allocation >> 56 != 0;
  free(allocation);

  started = owner;
  REPORT(
      "VM_CREATED pid=%d tid=%d art=%p hotspot=%p family=%u jre=%s "
      "jit=%s heap_tag=%d",
      getpid(), gettid(), art_vm, owner, profile.family, profile.name,
      interpreted            ? "interpreted"
      : GW_SNAPPY_JIT_STRESS ? "stress"
                             : "tiered",
      heap_tag);
  return 0;
}

static int hotspot_environment(JNIEnv *env) {
  JavaVM *owner = NULL;
  return started && env && (*env)->GetJavaVM(env, &owner) == JNI_OK &&
         owner == started;
}

static int report_adapter(const char *operation, int status,
                          const struct gw_loader_error *error) {
  REPORT(
      "VM_ADAPTER pid=%d tid=%d hotspot=%p operation=%s status=%d code=%d "
      "diagnostic=%s",
      getpid(), gettid(), started, operation, status, error->code,
      error->message);
  return status == GW_OK ? 0 : EPROTO;
}

int embedded_vm_install(JNIEnv *env) {
  const char *dir = getenv("GW_EMBEDDED_LIBDIR");
  if (!hotspot_environment(env) || !dir || dir[0] != '/') {
    return EINVAL;
  }

  struct gw_loader_error error = {0};
  int rc = gw_jvm_jni_set_profile(&profile, &error);
  if (rc != GW_OK) {
    return report_adapter("profile", rc, &error);
  }
  rc = gw_jvm_adapter_install(env, dir, NULL, &error);
  return report_adapter("install", rc, &error);
}

/* The cleanup carrier owns these JNI diagnostics and must release the VM's
 * unload lock even if restoring the original natives raises an exception.
 */
static int restore_exception(JNIEnv *env, const char *operation) {
  if (!(*env)->ExceptionCheck(env)) {
    return 0;
  }
  REPORT("VM_RESTORE_EXCEPTION pid=%d tid=%d operation=%s", getpid(), gettid(),
         operation);
  (*env)->ExceptionDescribe(env);
  (*env)->ExceptionClear(env);
  return 1;
}

static jobject unload_monitor(JNIEnv *env) {
  int legacy = profile.family == GW_JVM_CLASSLOADER_8;
  const char *owner =
      legacy ? "java/lang/ClassLoader" : "jdk/internal/loader/NativeLibraries";
  const char *type = legacy ? "Ljava/util/Vector;" : "Ljava/util/Set;";
  jclass cls = (*env)->FindClass(env, owner);
  if (restore_exception(env, owner) || !cls) {
    return NULL;
  }

  jfieldID field =
      (*env)->GetStaticFieldID(env, cls, "loadedLibraryNames", type);
  if (restore_exception(env, "loadedLibraryNames") || !field) {
    (*env)->DeleteLocalRef(env, cls);
    return NULL;
  }
  jobject lock = (*env)->GetStaticObjectField(env, cls, field);
  (*env)->DeleteLocalRef(env, cls);
  return restore_exception(env, "read_loadedLibraryNames") ? NULL : lock;
}

static int restore_adapter(JNIEnv *env) {
  struct gw_loader_error error = {0};
  int status = gw_jvm_adapter_restore(env, &error);
  int failed = report_adapter("restore", status, &error);
  return restore_exception(env, "restore") ? EPROTO : failed;
}

static int restore_with_monitor(JNIEnv *env) {
  /* The Java 8 finalizer and Java 17 Cleaner both hold loadedLibraryNames
   * across native unload, including JvmAdapter.forget. */
  jobject lock = unload_monitor(env);
  if (!lock) {
    return EPROTO;
  }

  jint entered = (*env)->MonitorEnter(env, lock);
  int failed = restore_exception(env, "MonitorEnter");
  if (entered != JNI_OK) {
    (*env)->DeleteLocalRef(env, lock);
    return EPROTO;
  }
  REPORT("VM_UNLOAD_MONITOR pid=%d tid=%d hotspot=%p stage=entered", getpid(),
         gettid(), started);
  if (!failed) {
    failed = restore_adapter(env);
  }

  jint exited = (*env)->MonitorExit(env, lock);
  int exit_exception = restore_exception(env, "MonitorExit");
  (*env)->DeleteLocalRef(env, lock);
  REPORT("VM_UNLOAD_MONITOR pid=%d tid=%d hotspot=%p stage=exited status=%d",
         getpid(), gettid(), started, exited);
  return failed || exited != JNI_OK || exit_exception ? EPROTO : 0;
}

static int restore_with_name_lock(JNIEnv *env, const char *key) {
  jclass cls = (*env)->FindClass(env, "jdk/internal/loader/NativeLibraries");
  if (restore_exception(env, "NativeLibraries") || !cls) {
    return EPROTO;
  }

  jmethodID acquire = (*env)->GetStaticMethodID(
      env, cls, "acquireNativeLibraryLock", "(Ljava/lang/String;)V");
  if (restore_exception(env, "resolve unload lock acquire") || !acquire) {
    return EPROTO;
  }
  jmethodID release = (*env)->GetStaticMethodID(
      env, cls, "releaseNativeLibraryLock", "(Ljava/lang/String;)V");
  if (restore_exception(env, "resolve unload lock release") || !release) {
    return EPROTO;
  }

  /* Java 21 and 25 serialize Unloader.run on the original library name.
   * The GNU image path can differ after the backend resolves an alias. */
  jstring name = (*env)->NewStringUTF(env, key);
  if (restore_exception(env, "create unload lock key") || !name) {
    return EPROTO;
  }
  (*env)->CallStaticVoidMethod(env, cls, acquire, name);
  if (restore_exception(env, "acquire unload lock")) {
    return EPROTO;
  }
  REPORT("VM_UNLOAD_NAME_LOCK pid=%d tid=%d hotspot=%p stage=entered", getpid(),
         gettid(), started);
  int failed = restore_adapter(env);

  (*env)->CallStaticVoidMethod(env, cls, release, name);
  int error = restore_exception(env, "release unload lock");
  REPORT("VM_UNLOAD_NAME_LOCK pid=%d tid=%d hotspot=%p stage=exited status=%d",
         getpid(), gettid(), started, error);
  return failed || error ? EPROTO : 0;
}

int embedded_vm_restore(JNIEnv *env, const char *unload_key) {
  if (!hotspot_environment(env) || (*env)->ExceptionCheck(env) || !unload_key ||
      !*unload_key) {
    return EINVAL;
  }
  if ((*env)->PushLocalFrame(env, 4) != JNI_OK) {
    return ENOMEM;
  }

  int status = profile.family == GW_JVM_NATIVE_LIBRARIES_19
                   ? restore_with_name_lock(env, unload_key)
                   : restore_with_monitor(env);
  (*env)->PopLocalFrame(env, NULL);
  return status;
}
