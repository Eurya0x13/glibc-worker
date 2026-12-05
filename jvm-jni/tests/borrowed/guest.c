#define _GNU_SOURCE
#include <jni.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

static int report = -1;
static _Thread_local int calls;
static _Thread_local jobject outer_reference, saved_reference;

JNIEXPORT jlong JNICALL Java_probe_borrowed_NativeMethods_captureEntryReference(
    JNIEnv *env, jobject self) {
  (void)env;
  saved_reference = self;
  return (jlong)(uintptr_t)self;
}

JNIEXPORT jboolean JNICALL
Java_probe_borrowed_NativeMethods_compareSavedReference(JNIEnv *env,
                                                        jobject self) {
  return (*env)->IsSameObject(env, saved_reference, self);
}

JNIEXPORT jint JNICALL Java_probe_borrowed_NativeMethods_reenterWithReference(
    JNIEnv *env, jobject self, jint depth) {
  jobject previous = outer_reference;
  if (previous && !(*env)->IsSameObject(env, previous, self)) {
    return -1;
  }
  if (!depth) {
    saved_reference = self;
    return 1;
  }

  jclass cls = (*env)->GetObjectClass(env, self);
  if (!cls) {
    return -2;
  }

  jmethodID callback =
      (*env)->GetMethodID(env, cls, "referenceCallback", "(I)I");
  (*env)->DeleteLocalRef(env, cls);
  if (!callback) {
    return -3;
  }

  outer_reference = self;
  jvalue args[] = {{.i = depth - 1}};
  jint result = (*env)->CallIntMethodA(env, self, callback, args);
  outer_reference = previous;
  if ((*env)->ExceptionCheck(env) || result != depth ||
      !(*env)->IsSameObject(env, self, self)) {
    return -4;
  }

  if (depth == 1) {
    /* The deepest entry has returned. Its token must already be stale
       while the parent entry is still active. */
    (void)(*env)->IsSameObject(env, saved_reference, self);
    if (!(*env)->ExceptionCheck(env)) {
      return -5;
    }
    (*env)->ExceptionClear(env);
    if (!(*env)->IsSameObject(env, self, self)) {
      return -6;
    }
  }

  return result + 1;
}

JNIEXPORT jboolean JNICALL
Java_probe_borrowed_NativeMethods_deleteEntryReference(JNIEnv *env,
                                                       jobject self) {
  saved_reference = self;
  (*env)->DeleteLocalRef(env, self);
  if ((*env)->ExceptionCheck(env)) {
    return JNI_FALSE;
  }

  (void)(*env)->IsSameObject(env, saved_reference, NULL);
  if (!(*env)->ExceptionCheck(env)) {
    return JNI_FALSE;
  }
  (*env)->ExceptionClear(env);
  return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_probe_borrowed_NativeMethods_retainThroughLocalFrame(JNIEnv *env,
                                                          jobject self) {
  if ((*env)->PushLocalFrame(env, 4) != JNI_OK) {
    return JNI_FALSE;
  }

  jobject copy = (*env)->NewLocalRef(env, self);
  jobject promoted = (*env)->PopLocalFrame(env, copy);
  return promoted && (*env)->IsSameObject(env, promoted, self);
}

JNIEXPORT jlong JNICALL Java_probe_borrowed_NativeMethods_export(
    JNIEnv *env, jclass cls, jint base, jlong offset, jdouble weight, jlong tp,
    jint tid) {
  (void)cls;
  if ((uintptr_t)__builtin_thread_pointer() != (uintptr_t)tp ||
      gettid() != tid) {
    return -1;
  }

  jclass payload = (*env)->FindClass(env, "probe/borrowed/Payload");
  jmethodID callback =
      payload ? (*env)->GetStaticMethodID(env, payload, "callback", "(JIJ)J")
              : NULL;
  if (!callback) {
    return -2;
  }

  volatile long double radicand = 81;
  if (sqrtl(radicand) != 9) {
    return -3;
  }

  jvalue args[] = {
      {.j = tp}, {.i = tid}, {.j = base + offset + (jlong)weight + ++calls}};
  return (*env)->CallStaticLongMethodA(env, payload, callback, args);
}

static jint JNICALL registered(JNIEnv *env, jclass cls, jstring value) {
  (void)cls;
  return (*env)->GetStringLength(env, value);
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
  (void)reserved;
  JNIEnv *env = NULL;
  if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
    return JNI_ERR;
  }

  jclass methods = (*env)->FindClass(env, "probe/borrowed/NativeMethods");
  if (!methods) {
    return JNI_ERR;
  }
  JNINativeMethod native = {"registered", "(Ljava/lang/String;)I", registered};
  if ((*env)->RegisterNatives(env, methods, &native, 1) != JNI_OK) {
    return JNI_ERR;
  }

  jclass payload = (*env)->FindClass(env, "probe/borrowed/Payload");
  jmethodID on_load =
      payload ? (*env)->GetStaticMethodID(env, payload, "onLoad", "()I") : NULL;
  if (!on_load) {
    return JNI_ERR;
  }
  report = (*env)->CallStaticIntMethodA(env, payload, on_load, NULL);
  return (*env)->ExceptionCheck(env) || report < 0 ? JNI_ERR : JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM *vm, void *reserved) {
  (void)vm;
  (void)reserved;
  if (report >= 0) {
    ssize_t written = write(report, calls == 0 ? "u" : "e", 1);
    (void)written;
  }
}
