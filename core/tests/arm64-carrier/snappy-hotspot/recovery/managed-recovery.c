#define _GNU_SOURCE
#include "managed-recovery.h"
#include "recovery-cases.h"
#include <pthread.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ANDROID__)
#include <android/log.h>
#define CASE_ERROR(...) \
  __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM", __VA_ARGS__)
#else
#include <stdio.h>
#define CASE_ERROR(...) fprintf(stderr, __VA_ARGS__)
#endif

struct recovery_call {
  JNIEnv *env;
  struct session *session;
  jclass type, transfer_type;
  jobject token, replacement, monitor, receiver;
  jmethodID run, check, construct_transfer;
  int behavior, continued;
  size_t released;
};

enum resource_kind { FRAME, MONITOR, ARRAY };

struct resource {
  enum resource_kind kind;
  jobject object;
  jbyte *view;
};

struct native_entry {
  JNIEnv facade;
  struct recovery_call *call;
  JNIEnv *env;
  jclass type;
  struct resource *resources;
  size_t count, capacity;
  int kind;
};

static _Thread_local struct recovery_call *current;

static struct native_entry *native_entry(JNIEnv *facade) {
  struct native_entry *entry = (void *)facade;
  if (entry->call->session->recovery.on_detached_stack()) {
    /* HotSpot still owns the native transition on the carrier stack. */
    abort();
  }
  return entry;
}

static int reserve(struct native_entry *entry) {
  if (entry->count != entry->capacity) {
    return 1;
  }
  if (entry->capacity > SIZE_MAX / sizeof(struct resource) / 2) {
    return 0;
  }

  size_t capacity = entry->capacity ? entry->capacity * 2 : 4;
  struct resource *resources =
      realloc(entry->resources, capacity * sizeof *resources);
  if (!resources) {
    return 0;
  }

  entry->resources = resources;
  entry->capacity = capacity;
  return 1;
}

static void forget(struct native_entry *entry, enum resource_kind kind,
                   jobject object, jbyte *view) {
  for (size_t i = entry->count; i; --i) {
    struct resource *item = &entry->resources[i - 1];
    if (item->kind == kind && item->object == object && item->view == view) {
      memmove(item, item + 1, (entry->count - i) * sizeof *item);
      --entry->count;
      return;
    }
  }
}

static jint JNICALL push_frame(JNIEnv *facade, jint count) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  if (!reserve(entry)) {
    return JNI_ERR;
  }

  jint result = (*env)->PushLocalFrame(env, count);
  if (result == JNI_OK) {
    entry->resources[entry->count++] = (struct resource){.kind = FRAME};
  }
  return result;
}

static jobject JNICALL pop_frame(JNIEnv *facade, jobject reference) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  if (!entry->count || entry->resources[entry->count - 1].kind != FRAME) {
    return NULL;
  }

  --entry->count;
  return (*env)->PopLocalFrame(env, reference);
}

static jint JNICALL enter_monitor(JNIEnv *facade, jobject object) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  if (!reserve(entry)) {
    return JNI_ERR;
  }

  jint result = (*env)->MonitorEnter(env, object);
  if (result == JNI_OK) {
    entry->resources[entry->count++] = (struct resource){MONITOR, object, NULL};
  }
  return result;
}

static jint JNICALL exit_monitor(JNIEnv *facade, jobject object) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  jint result = (*env)->MonitorExit(env, object);
  if (result == JNI_OK) {
    forget(entry, MONITOR, object, NULL);
  }
  return result;
}

static jbyteArray JNICALL new_array(JNIEnv *facade, jsize size) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  return (*env)->NewByteArray(env, size);
}

static jbyte *JNICALL get_elements(JNIEnv *facade, jbyteArray array,
                                   jboolean *copied) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  if (!reserve(entry)) {
    return NULL;
  }

  jbyte *view = (*env)->GetByteArrayElements(env, array, copied);
  if (view) {
    entry->resources[entry->count++] = (struct resource){ARRAY, array, view};
  }
  return view;
}

static void JNICALL release_elements(JNIEnv *facade, jbyteArray array,
                                     jbyte *view, jint mode) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  (*env)->ReleaseByteArrayElements(env, array, view, mode);
  if (mode != JNI_COMMIT) {
    forget(entry, ARRAY, array, view);
  }
}

static jmethodID JNICALL static_method(JNIEnv *facade, jclass type,
                                       const char *name, const char *sig) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  return (*env)->GetStaticMethodID(env, type, name, sig);
}

static jmethodID JNICALL instance_method(JNIEnv *facade, jclass type,
                                         const char *name, const char *sig) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  return (*env)->GetMethodID(env, type, name, sig);
}

static jboolean JNICALL same_object(JNIEnv *facade, jobject a, jobject b) {
  struct native_entry *entry = native_entry(facade);
  JNIEnv *env = entry->env;
  return (*env)->IsSameObject(env, a, b);
}

static int release_all(struct native_entry *entry) {
  JNIEnv *env = entry->env;
  int error = 0;
  while (entry->count) {
    struct resource resource = entry->resources[--entry->count];
    switch (resource.kind) {
      case ARRAY:
        (*env)->ReleaseByteArrayElements(env, resource.object, resource.view,
                                         JNI_ABORT);
        break;
      case MONITOR:
        if ((*env)->MonitorExit(env, resource.object) != JNI_OK) {
          error = EPROTO;
        }
        break;
      case FRAME:
        (*env)->PopLocalFrame(env, NULL);
        break;
    }
  }
  return error;
}

static int invoke_inner(void *opaque) {
  struct native_entry *entry = opaque;
  struct recovery_call *call = entry->call;
  jint(JNICALL * method)(JNIEnv *, jclass, jobject, jboolean) =
      call->session->recovery.inner;
  return method(&entry->facade, entry->type, call->monitor,
                call->behavior != RECOVERY_NORMAL);
}

#define DECLARE_CALLS(result, name, type)                            \
  static result JNICALL name(JNIEnv *, type, jmethodID, ...);        \
  static result JNICALL name##V(JNIEnv *, type, jmethodID, va_list); \
  static result JNICALL name##A(JNIEnv *, type, jmethodID, const jvalue *)

DECLARE_CALLS(void, static_void, jclass);
DECLARE_CALLS(void, instance_void, jobject);
DECLARE_CALLS(jboolean, static_boolean, jclass);
DECLARE_CALLS(jobject, instance_object, jobject);
#undef DECLARE_CALLS

#if defined(__ANDROID__)
typedef struct JNINativeInterface recovery_jni_table;
#else
typedef struct JNINativeInterface_ recovery_jni_table;
#endif

static const recovery_jni_table table = {
    .PushLocalFrame = push_frame,
    .PopLocalFrame = pop_frame,
    .MonitorEnter = enter_monitor,
    .MonitorExit = exit_monitor,
    .NewByteArray = new_array,
    .GetByteArrayElements = get_elements,
    .ReleaseByteArrayElements = release_elements,
    .GetStaticMethodID = static_method,
    .GetMethodID = instance_method,
    .IsSameObject = same_object,
    .CallStaticVoidMethod = static_void,
    .CallStaticVoidMethodV = static_voidV,
    .CallStaticVoidMethodA = static_voidA,
    .CallStaticBooleanMethod = static_boolean,
    .CallStaticBooleanMethodV = static_booleanV,
    .CallStaticBooleanMethodA = static_booleanA,
    .CallVoidMethod = instance_void,
    .CallVoidMethodV = instance_voidV,
    .CallVoidMethodA = instance_voidA,
    .CallObjectMethod = instance_object,
    .CallObjectMethodV = instance_objectV,
    .CallObjectMethodA = instance_objectA,
};

static int dispatch_inner(struct recovery_call *call, JNIEnv *env,
                          jclass type) {
  struct session *p = call->session;
  int result = p->enter(p->token, p->ticket);
  if (result) {
    return result;
  }

  struct native_entry entry = {
      .facade = &table, .call = call, .env = env, .type = type};
  result = p->recovery.call(invoke_inner, &entry);
  int left = p->leave(p->token, p->ticket);

  /* The abandoned DSO frame acquired these resources through the JNI table.
   * Release them before returning to Java with a pending exception. */
  size_t count = entry.count;
  int error = release_all(&entry);
  free(entry.resources);
  if (left || error) {
    return left ? left : error;
  }
  call->released += count;
  return result;
}

static void report_failure(JNIEnv *env) {
  if (!(*env)->ExceptionCheck(env)) {
    jclass error = (*env)->FindClass(env, "java/lang/IllegalStateException");
    if (error) {
      (*env)->ThrowNew(env, error, "Native recovery failed");
      (*env)->DeleteLocalRef(env, error);
    }
  }
}

static jint JNICALL request_native(JNIEnv *env, jclass type) {
  struct recovery_call *call = current;
  if (call && call->env == env) {
    int result = dispatch_inner(call, env, type);
    if (!result ||
        (result == RECOVERY_REQUESTED && !(*env)->ExceptionCheck(env) &&
         (*env)->Throw(env, call->token) == JNI_OK)) {
      return 0;
    }
    call->session->recovery.cancel();
    if (result > 0) {
      return result;
    }
  }
  report_failure(env);
  return EPROTO;
}

static int begin_java(struct native_entry *entry) {
  struct recovery_call *call = entry->call;
  if (call->behavior >= 0) {
    return 1;
  }

  struct recovery_endpoint *recovery = &call->session->recovery;
  if (dispatch_inner(call, entry->env, entry->type) == RECOVERY_REQUESTED) {
    recovery->resume();
  }
  recovery->cancel();
  report_failure(entry->env);
  return 0;
}

static int finish_java(struct native_entry *entry) {
  struct recovery_call *call = entry->call;
  struct recovery_endpoint *recovery = &call->session->recovery;
  JNIEnv *env = entry->env;
  jthrowable thrown = (*env)->ExceptionOccurred(env);
  if (!thrown) {
    recovery->cancel();
    return 1;
  }

  (*env)->ExceptionClear(env);
  int matched = (*env)->IsSameObject(env, thrown, call->token);
  if (!matched) {
    recovery->cancel();
    (*env)->Throw(env, thrown);
  }
  (*env)->DeleteLocalRef(env, thrown);
  if (matched) {
    recovery->resume();
    report_failure(env);
  }
  return 0;
}

/* End a locally opened va_list before finish_java can replay a native jump.
 * V and A entries borrow their caller's argument buffers. */
#define DEFINE_VOID_CALLS(name, method, type)                                  \
  static void JNICALL name(JNIEnv *facade, type receiver, jmethodID id, ...) { \
    struct native_entry *entry = native_entry(facade);                         \
    if (!begin_java(entry)) {                                                  \
      return;                                                                  \
    }                                                                          \
    JNIEnv *env = entry->env;                                                  \
    va_list args;                                                              \
    va_start(args, id);                                                        \
    (*env)->method##V(env, receiver, id, args);                                \
    va_end(args);                                                              \
    finish_java(entry);                                                        \
  }                                                                            \
  static void JNICALL name##V(JNIEnv *facade, type receiver, jmethodID id,     \
                              va_list args) {                                  \
    struct native_entry *entry = native_entry(facade);                         \
    if (begin_java(entry)) {                                                   \
      JNIEnv *env = entry->env;                                                \
      (*env)->method##V(env, receiver, id, args);                              \
      finish_java(entry);                                                      \
    }                                                                          \
  }                                                                            \
  static void JNICALL name##A(JNIEnv *facade, type receiver, jmethodID id,     \
                              const jvalue *args) {                            \
    struct native_entry *entry = native_entry(facade);                         \
    if (begin_java(entry)) {                                                   \
      JNIEnv *env = entry->env;                                                \
      (*env)->method##A(env, receiver, id, args);                              \
      finish_java(entry);                                                      \
    }                                                                          \
  }

#define DEFINE_VALUE_CALLS(result, empty, name, method, type)                \
  static result JNICALL name(JNIEnv *facade, type receiver, jmethodID id,    \
                             ...) {                                          \
    struct native_entry *entry = native_entry(facade);                       \
    if (!begin_java(entry)) {                                                \
      return empty;                                                          \
    }                                                                        \
    JNIEnv *env = entry->env;                                                \
    va_list args;                                                            \
    va_start(args, id);                                                      \
    result value = (*env)->method##V(env, receiver, id, args);               \
    va_end(args);                                                            \
    return finish_java(entry) ? value : empty;                               \
  }                                                                          \
  static result JNICALL name##V(JNIEnv *facade, type receiver, jmethodID id, \
                                va_list args) {                              \
    struct native_entry *entry = native_entry(facade);                       \
    if (!begin_java(entry)) {                                                \
      return empty;                                                          \
    }                                                                        \
    JNIEnv *env = entry->env;                                                \
    result value = (*env)->method##V(env, receiver, id, args);               \
    return finish_java(entry) ? value : empty;                               \
  }                                                                          \
  static result JNICALL name##A(JNIEnv *facade, type receiver, jmethodID id, \
                                const jvalue *args) {                        \
    struct native_entry *entry = native_entry(facade);                       \
    if (!begin_java(entry)) {                                                \
      return empty;                                                          \
    }                                                                        \
    JNIEnv *env = entry->env;                                                \
    result value = (*env)->method##A(env, receiver, id, args);               \
    return finish_java(entry) ? value : empty;                               \
  }

DEFINE_VOID_CALLS(static_void, CallStaticVoidMethod, jclass)
DEFINE_VOID_CALLS(instance_void, CallVoidMethod, jobject)
DEFINE_VALUE_CALLS(jboolean, JNI_FALSE, static_boolean, CallStaticBooleanMethod,
                   jclass)
DEFINE_VALUE_CALLS(jobject, NULL, instance_object, CallObjectMethod, jobject)
#undef DEFINE_VOID_CALLS
#undef DEFINE_VALUE_CALLS

static int invoke_outer(void *opaque) {
  struct native_entry *entry = opaque;
  struct recovery_call *call = entry->call;
  jint(JNICALL * method)(JNIEnv *, jclass, jint, jint, jobject) =
      call->session->recovery.outer;
  return method(&entry->facade, entry->type, entry->kind, call->behavior,
                call->receiver);
}

static jint JNICALL run_native(JNIEnv *env, jclass type, jint kind,
                               jint behavior) {
  struct recovery_call *call = current;
  if (!call || call->env != env || call->behavior != behavior) {
    report_failure(env);
    return EPROTO;
  }

  struct native_entry entry = {
      .facade = &table, .call = call, .env = env, .type = type, .kind = kind};
  int result = call->session->recovery.call(invoke_outer, &entry);
  int error = release_all(&entry);
  free(entry.resources);
  return error ? error : result;
}

static jobject global_static(JNIEnv *env, jclass type, const char *name,
                             const char *signature) {
  jfieldID id = (*env)->GetStaticFieldID(env, type, name, signature);
  if (!id || (*env)->ExceptionCheck(env)) {
    return NULL;
  }
  jobject local = (*env)->GetStaticObjectField(env, type, id);
  if (!local || (*env)->ExceptionCheck(env)) {
    return NULL;
  }
  /* A nested native method has its own HotSpot local reference frame. */
  jobject reference = (*env)->NewGlobalRef(env, local);
  (*env)->DeleteLocalRef(env, local);
  return reference;
}

static int prepare(struct recovery_call *call, JNIEnv *env, struct session *p) {
  call->env = env;
  call->session = p;
  call->type = (*env)->FindClass(env, "probe/snappy/RecoveryWindow");
  jclass type = call->type;
  if (!type || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  call->check = (*env)->GetStaticMethodID(env, type, "check", "(II)Z");
  if (!call->check || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  call->run = (*env)->GetStaticMethodID(env, type, "runNative", "(II)I");
  if (!call->run || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }

  call->receiver =
      global_static(env, type, "RECEIVER", "Lprobe/snappy/RecoveryWindow;");
  if (!call->receiver || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  call->monitor = global_static(env, type, "JNI_LOCK", "Ljava/lang/Object;");
  if (!call->monitor || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  call->transfer_type =
      (*env)->FindClass(env, "probe/snappy/RecoveryWindow$Transfer");
  if (!call->transfer_type || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  call->construct_transfer =
      (*env)->GetMethodID(env, call->transfer_type, "<init>", "()V");
  if (!call->construct_transfer || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  call->replacement =
      global_static(env, type, "REPLACEMENT", "Ljava/lang/Error;");
  if (!call->replacement || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }

  JNINativeMethod methods[] = {{"runNative", "(II)I", (void *)run_native},
                               {"request", "()I", (void *)request_native}};
  return (*env)->RegisterNatives(env, type, methods, 2) == JNI_OK ? 0 : EPROTO;
}

static int run_case(struct recovery_call *call, int behavior, int context,
                    int finalized) {
  JNIEnv *env = call->env;
  call->behavior = behavior;
  call->released = 0;

  jobject token =
      (*env)->NewObject(env, call->transfer_type, call->construct_transfer);
  if (!token || (*env)->ExceptionCheck(env)) {
    return ENOMEM;
  }
  call->token = (*env)->NewGlobalRef(env, token);
  (*env)->DeleteLocalRef(env, token);
  if (!call->token || (*env)->ExceptionCheck(env)) {
    return ENOMEM;
  }

  current = call;
  jint result = (*env)->CallStaticIntMethod(env, call->type, call->run, context,
                                            behavior);
  current = NULL;

  jthrowable thrown = (*env)->ExceptionOccurred(env);
  if (thrown) {
    (*env)->ExceptionClear(env);
    int replacement = (*env)->IsSameObject(env, thrown, call->replacement);
    if (!replacement || behavior != 2) {
      (*env)->Throw(env, thrown);
      (*env)->DeleteLocalRef(env, thrown);
      return EPROTO;
    }
    (*env)->DeleteLocalRef(env, thrown);
  } else if (behavior == 2) {
    return EPROTO;
  }
  int expected = behavior >= 1 ? 0 : 71;
  if (result != expected || call->released != (behavior == 3 ? 0 : 3)) {
    CASE_ERROR(
        "Recovery kind=%d behavior=%d result=%d expected=%d released=%zu\n",
        context, behavior, result, expected, call->released);
    return EPROTO;
  }

  jboolean entered = (*env)->CallStaticBooleanMethod(
      env, call->type, call->check, finalized, call->continued);
  return !(*env)->ExceptionCheck(env) && entered ? 0 : EPROTO;
}

static int check_case(struct recovery_call *call, int behavior, int kind,
                      int *finalized) {
  *finalized += behavior >= 0;
  call->continued += behavior == RECOVERY_NORMAL;
  int error = run_case(call, behavior, kind, *finalized);
  (*call->env)->DeleteGlobalRef(call->env, call->token);
  call->token = NULL;
  if (error) {
    CASE_ERROR(
        "Recovery kind=%d behavior=%d finalized=%d continued=%d error=%d\n",
        kind, behavior, *finalized, call->continued, error);
  }
  return error;
}

static int run_matrix(struct recovery_call *call) {
  const int behaviors[] = {
      -1, -1, 0, 0, 1, 2, RECOVERY_NORMAL, RECOVERY_NORMAL};
  int finalized = 0;
  int error = 0;
  for (unsigned i = 0; i < sizeof behaviors / sizeof *behaviors && !error;
       ++i) {
    error = check_case(call, behaviors[i], i % 2, &finalized);
  }
  for (int variant = 1; variant < RECOVERY_VARIANTS && !error; ++variant) {
    int callback = variant << RECOVERY_KIND_BITS;
    error = check_case(call, 0, callback | RECOVERY_JUMP, &finalized);
    if (!error) {
      error = check_case(call, 0, callback | RECOVERY_CONTEXT, &finalized);
    }
    if (!error) {
      error = check_case(call, RECOVERY_NORMAL, callback | RECOVERY_JUMP,
                         &finalized);
    }
  }
  for (int kind = RECOVERY_PARK; kind <= RECOVERY_SUSPENDED && !error; ++kind) {
    error = check_case(call, RECOVERY_NORMAL, kind, &finalized);
    if (!error) {
      int object_array = (RECOVERY_VARIANTS - 1) << RECOVERY_KIND_BITS;
      error =
          check_case(call, RECOVERY_NORMAL, object_array | kind, &finalized);
    }
  }
  return error;
}

static int configure_stack(struct session *p) {
  pthread_attr_t attr;
  int error = pthread_getattr_np(pthread_self(), &attr);
  if (error) {
    return error;
  }
  void *base;
  size_t size;
  error = pthread_attr_getstack(&attr, &base, &size);
  pthread_attr_destroy(&attr);
  if (!error) {
    p->recovery.set_carrier_stack((uintptr_t)base, size);
  }
  return error;
}

int managed_recovery_run(JNIEnv *env, struct session *p) {
  if (!p->recovery.call || !p->recovery.outer || !p->recovery.inner ||
      (*env)->PushLocalFrame(env, 8) != JNI_OK) {
    return EINVAL;
  }
  struct recovery_call call = {0};
  int error = configure_stack(p);
  if (!error) {
    error = prepare(&call, env, p);
  }
  if (!error) {
    error = run_matrix(&call);
    jthrowable thrown = (*env)->ExceptionOccurred(env);
    if (thrown) {
      (*env)->ExceptionClear(env);
    }
    if ((*env)->UnregisterNatives(env, call.type) != JNI_OK && !error) {
      error = EPROTO;
    }
    if (thrown) {
      (*env)->Throw(env, thrown);
    }
  }
  (*env)->DeleteGlobalRef(env, call.replacement);
  (*env)->DeleteGlobalRef(env, call.monitor);
  (*env)->DeleteGlobalRef(env, call.receiver);
  (*env)->PopLocalFrame(env, NULL);
  return error;
}
