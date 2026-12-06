#define _GNU_SOURCE
#include <jni.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

static int report = -1;
static _Thread_local int calls;
static _Thread_local jobject outer_reference, saved_reference;
static _Thread_local jobject outer_argument;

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
    saved_reference = (*env)->NewLocalRef(env, self);
    return saved_reference ? 1 : -1;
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

  jobject retained = (*env)->NewLocalRef(env, self);
  if (!retained) {
    return -4;
  }
  /* The receiver is a native argument. Use the new local after Java restores
     this invocation's handle block. */
  outer_reference = self;
  jvalue args[] = {{.i = depth - 1}};
  jint result = (*env)->CallIntMethodA(env, self, callback, args);
  outer_reference = previous;
  if ((*env)->ExceptionCheck(env) || result != depth ||
      !(*env)->IsSameObject(env, self, retained)) {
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

static int rejects_local(JNIEnv *env, jobject token) {
  (*env)->IsSameObject(env, token, NULL);
  if (!(*env)->ExceptionCheck(env)) {
    return 0;
  }
  (*env)->ExceptionClear(env);
  return 1;
}

JNIEXPORT jobject JNICALL
Java_probe_borrowed_NativeMethods_roundtripCallbackLocals(JNIEnv *env,
                                                          jobject self) {
  jobject outer = (*env)->NewLocalRef(env, self);
  if (!outer || (*env)->PushLocalFrame(env, 16) != JNI_OK) {
    return NULL;
  }

  /* Keep enough results alive to exercise both carrier and shared storage. */
  jobject locals[16];
  for (unsigned i = 0; i < sizeof locals / sizeof *locals; i++) {
    locals[i] = (*env)->NewLocalRef(env, outer);
    if (!locals[i]) {
      (*env)->PopLocalFrame(env, NULL);
      return NULL;
    }
  }

  jobject promoted = (*env)->PopLocalFrame(env, locals[15]);
  if (!promoted || !(*env)->IsSameObject(env, outer, promoted) ||
      !rejects_local(env, locals[0]) || !rejects_local(env, locals[15])) {
    return NULL;
  }

  (*env)->DeleteLocalRef(env, outer);
  saved_reference = (*env)->NewLocalRef(env, promoted);
  if (!saved_reference || saved_reference == outer ||
      !rejects_local(env, outer)) {
    return NULL;
  }
  return promoted;
}

JNIEXPORT jint JNICALL Java_probe_borrowed_NativeMethods_reenterWithArguments(
    JNIEnv *env, jobject self, jobject kept, jobject erased, jobject absent,
    jint depth) {
  /* The low word identifies an entry token rather than a shared-table slot. */
  if (!kept || !erased || absent || kept == erased ||
      (uint32_t)(uintptr_t)kept < UINT32_C(0xffffffe0) ||
      (uint32_t)(uintptr_t)erased < UINT32_C(0xffffffe0)) {
    return -1;
  }

  jobject previous = outer_argument;
  if (previous && !(*env)->IsSameObject(env, previous, kept)) {
    return -2;
  }
  if (!depth) {
    (*env)->DeleteLocalRef(env, erased);
    if ((*env)->ExceptionCheck(env)) {
      return -3;
    }
    (void)(*env)->IsSameObject(env, erased, NULL);
    if (!(*env)->ExceptionCheck(env)) {
      return -4;
    }
    (*env)->ExceptionClear(env);
    saved_reference = kept;
    return (*env)->IsSameObject(env, kept, previous) ? 1 : -5;
  }

  jclass cls = (*env)->GetObjectClass(env, self);
  if (!cls) {
    return -6;
  }
  jmethodID callback = (*env)->GetMethodID(
      env, cls, "argumentCallback", "(Ljava/lang/Object;Ljava/lang/Object;I)I");
  (*env)->DeleteLocalRef(env, cls);
  if (!callback) {
    return -7;
  }

  outer_argument = kept;
  jvalue args[] = {{.l = kept}, {.l = erased}, {.i = depth - 1}};
  jint result = (*env)->CallIntMethodA(env, self, callback, args);
  outer_argument = previous;
  if ((*env)->ExceptionCheck(env) || result != depth ||
      !(*env)->IsSameObject(env, kept, kept) ||
      !(*env)->IsSameObject(env, erased, erased)) {
    return -8;
  }

  if (depth == 1) {
    (void)(*env)->IsSameObject(env, saved_reference, kept);
    if (!(*env)->ExceptionCheck(env)) {
      return -9;
    }
    (*env)->ExceptionClear(env);
    if (!(*env)->IsSameObject(env, kept, previous)) {
      return -10;
    }
  }
  return result + 1;
}

JNIEXPORT jobject JNICALL Java_probe_borrowed_NativeMethods_returnEntryArgument(
    JNIEnv *env, jobject self, jobject kept, jobject absent) {
  (void)env;
  (void)self;
  saved_reference = kept;
  return !absent && (uint32_t)(uintptr_t)kept >= UINT32_C(0xffffffe0) ? kept
                                                                      : NULL;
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
  jlong result = (*env)->CallStaticLongMethodA(env, payload, callback, args);
  if ((*env)->ExceptionCheck(env)) {
    return result;
  }
  return (*env)->GetObjectRefType(env, payload) == JNILocalRefType ? result
                                                                   : -4;
}

static jint JNICALL registered(JNIEnv *env, jclass cls, jstring value) {
  (void)cls;
  return (*env)->GetStringLength(env, value);
}

static const char wide_descriptor[] =
    "(IIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIDLjava/lang/Object;)I";

static jint JNICALL wide(JNIEnv *env, jclass cls, jint a0, jint a1, jint a2,
                         jint a3, jint a4, jint a5, jint a6, jint a7, jint a8,
                         jint a9, jint a10, jint a11, jint a12, jint a13,
                         jint a14, jint a15, jint a16, jint a17, jint a18,
                         jint a19, jint a20, jint a21, jint a22, jint a23,
                         jint a24, jint a25, jint a26, jint a27, jint a28,
                         jint a29, jint a30, jint a31, jint a32, jdouble weight,
                         jobject last) {
  jmethodID callback =
      (*env)->GetStaticMethodID(env, cls, "wideCallback", wide_descriptor);
  if (!callback) {
    return JNI_ERR;
  }

  jvalue args[] = {
      {.i = a0},  {.i = a1},  {.i = a2},  {.i = a3},     {.i = a4},  {.i = a5},
      {.i = a6},  {.i = a7},  {.i = a8},  {.i = a9},     {.i = a10}, {.i = a11},
      {.i = a12}, {.i = a13}, {.i = a14}, {.i = a15},    {.i = a16}, {.i = a17},
      {.i = a18}, {.i = a19}, {.i = a20}, {.i = a21},    {.i = a22}, {.i = a23},
      {.i = a24}, {.i = a25}, {.i = a26}, {.i = a27},    {.i = a28}, {.i = a29},
      {.i = a30}, {.i = a31}, {.i = a32}, {.d = weight}, {.l = last}};
  return (*env)->CallStaticIntMethodA(env, cls, callback, args);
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
  JNINativeMethod natives[] = {
      {"registered", "(Ljava/lang/String;)I", registered},
      {"wide", (char *)wide_descriptor, wide},
  };
  if ((*env)->RegisterNatives(env, methods, natives, 2) != JNI_OK) {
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
