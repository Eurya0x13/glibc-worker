#define _GNU_SOURCE
#include <jni.h>
#include <math.h>
#include <sched.h>
#include <stdint.h>
#include <unistd.h>

static int report = -1;
static int vm_handles;
static _Thread_local int calls;
static _Thread_local jobject outer_reference, saved_reference;
static _Thread_local jobject outer_argument;

JNIEXPORT jlong JNICALL Java_probe_borrowed_NativeMethods_scalar(
    JNIEnv *env, jclass cls, jlong a, jint b, jlong c, jint d, jlong e, jint f) {
  if (!a) {
    jmethodID callback = (*env)->GetStaticMethodID(env, cls, "scalarCallback", "(I)J");
    if (!callback) return -1;
    jvalue args[] = {{.i = b}};
    jlong value = (*env)->CallStaticLongMethodA(env, cls, callback, args);
    if ((*env)->ExceptionCheck(env)) return -1;
    if (!(*env)->IsSameObject(env, cls, cls)) return -2;
    return value;
  }
  return a ^ b ^ c ^ d ^ e ^ f;
}

// ABI-compatible reference arguments, different Java descriptors. The
// integrated build exports only the ambiguous short name. Reflection
// cannot select a descriptor for it, so an accidental fallback must fail.
#ifdef GW_TEST_BAMBOO_LOADER
JNIEXPORT jobject JNICALL Java_probe_borrowed_NativeMethods_shared(
    JNIEnv *env, jclass cls, jobject value) {
  (void)env;
  (void)cls;
  return value;
}
#else
JNIEXPORT jobject JNICALL Java_probe_borrowed_NativeMethods_shared__Ljava_lang_Object_2(
    JNIEnv *env, jclass cls, jobject value) {
  (void)env;
  (void)cls;
  return value;
}

JNIEXPORT jstring JNICALL Java_probe_borrowed_NativeMethods_shared__Ljava_lang_String_2(
    JNIEnv *env, jclass cls, jstring value) {
  (void)env;
  (void)cls;
  return value;
}
#endif

JNIEXPORT jboolean JNICALL
Java_probe_borrowed_NativeMethods_verifyCurrentCpu(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  /* A borrowed carrier has no registered GNU rseq area. Compare against
     getcpu without pinning the Java thread or assuming a specific topology. */
  for (int attempt = 0; attempt < 8; ++attempt) {
    unsigned before, after;
    if (getcpu(&before, NULL)) {
      return JNI_FALSE;
    }
    int cpu = sched_getcpu();
    if (cpu < 0 || getcpu(&after, NULL)) {
      return JNI_FALSE;
    }
    if (before == after && (unsigned)cpu == before) {
      return JNI_TRUE;
    }
  }
  return JNI_FALSE;
}

#if defined(__aarch64__)
JNIEXPORT jdouble JNICALL Java_probe_borrowed_NativeMethods_roundingProbe(
    JNIEnv *env, jclass cls, jboolean nested) {
  jmethodID method =
      (*env)->GetStaticMethodID(env, cls, "roundingCallback", "(DDZ)D");
  if (!method) {
    return -1;
  }
  jvalue args[] = {{.d = 1.0}, {.d = 0x1.8p-53}, {.z = nested}};
  uint64_t original, status, resumed, resumed_status;
  __asm__ volatile("mrs %0, fpcr; mrs %1, fpsr" : "=r"(original), "=r"(status));
  uint64_t down = (original & ~(3UL << 22)) | (2UL << 22);
  /* Exercise both independent restore branches. Java's inexact addition
     must not erase a Guest status flag or leak its own flag back. */
  jdouble value = 0;
  for (unsigned i = 0; i < 4; ++i) {
    uint64_t control = (i & 1) ? down : original;
    uint64_t flags = (i & 2) ? 2 : 0; /* FPSR.DZC */
    __asm__ volatile("msr fpcr, %0; msr fpsr, %1"
                     : : "r"(control), "r"(flags) : "memory");
    value = (*env)->CallStaticDoubleMethodA(env, cls, method, args);
    __asm__ volatile("mrs %0, fpcr; mrs %1, fpsr; msr fpcr, %2; msr fpsr, %3"
                     : "=&r"(resumed), "=&r"(resumed_status)
                     : "r"(original), "r"(status)
                     : "memory");
    if (value != 0x1.0000000000001p0) {
      return value;
    }
    if (resumed != control || resumed_status != flags) {
      return -2;
    }
  }
  return value;
}
#endif

static int is_carrier_local(jobject token) {
  return token && (vm_handles || (uint32_t)(uintptr_t)token >= UINT32_C(0xffffffe0));
}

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

  if (depth == 1 && !vm_handles) {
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

  if (vm_handles) return JNI_TRUE;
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
  enum { LOCAL_COUNT = 64 };

  jobject outer = (*env)->NewLocalRef(env, self);
  if (!is_carrier_local(outer) ||
      (*env)->PushLocalFrame(env, LOCAL_COUNT) != JNI_OK) {
    return NULL;
  }

  /* Exceed the inline callback capacity. Growth should keep the results on
   * this carrier and must preserve both the parent frame and token epochs. */
  jobject locals[LOCAL_COUNT];
  for (unsigned i = 0; i < sizeof locals / sizeof *locals; i++) {
    locals[i] = (*env)->NewLocalRef(env, outer);
    if (!is_carrier_local(locals[i])) {
      (*env)->PopLocalFrame(env, NULL);
      return NULL;
    }
  }

  jobject last = locals[LOCAL_COUNT - 1];
  jobject promoted = (*env)->PopLocalFrame(env, last);
  if (!is_carrier_local(promoted) ||
      !(*env)->IsSameObject(env, outer, promoted) ||
      (!vm_handles && (!rejects_local(env, locals[0]) || !rejects_local(env, last)))) {
    return NULL;
  }

  (*env)->DeleteLocalRef(env, outer);
  saved_reference = (*env)->NewLocalRef(env, promoted);
  if (!saved_reference ||
      (!vm_handles && (saved_reference == outer || !rejects_local(env, outer)))) {
    return NULL;
  }
  return promoted;
}

JNIEXPORT jint JNICALL Java_probe_borrowed_NativeMethods_reenterWithArguments(
    JNIEnv *env, jobject self, jobject kept, jobject erased, jobject absent,
    jint depth) {
  /* The low word identifies an entry token rather than a shared-table slot. */
  if (!is_carrier_local(kept) || !is_carrier_local(erased) || absent ||
      kept == erased) {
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
    if (vm_handles) return (*env)->IsSameObject(env, kept, previous) ? 1 : -5;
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

  if (depth == 1 && !vm_handles) {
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

JNIEXPORT jobject JNICALL Java_probe_borrowed_NativeMethods_mixedEntry(
    JNIEnv *env, jobject self, jobject alias, jint a, jobject absent,
    jdouble weight, jlong b, jint c, jobject last) {
  if (a != 17 || absent || weight != 2.5 || b != INT64_C(0x100000001) ||
      c != -7 || !(*env)->IsSameObject(env, self, alias)) {
    return NULL;
  }
  return last;
}

JNIEXPORT jobject JNICALL Java_probe_borrowed_NativeMethods_returnEntryArgument(
    JNIEnv *env, jobject self, jobject kept, jobject absent) {
  (void)env;
  (void)self;
  saved_reference = kept;
  return !absent && is_carrier_local(kept) ? kept : NULL;
}

JNIEXPORT jboolean JNICALL
Java_probe_borrowed_NativeMethods_verifyWideLocalArguments(
    JNIEnv *env, jobject self, jobject a0, jobject a1, jobject a2, jobject a3,
    jobject a4, jobject a5, jobject a6, jobject a7, jobject a8, jobject a9,
    jobject a10, jobject a11, jobject a12, jobject a13, jobject a14,
    jobject a15, jobject a16, jobject a17, jobject a18, jobject a19,
    jobject a20, jobject a21, jobject a22, jobject a23, jobject a24,
    jobject a25, jobject a26, jobject a27, jobject a28, jobject a29,
    jobject a30, jobject a31, jobject a32, jobject a33, jobject a34,
    jobject a35) {
  const jobject refs[] = {a0,  a1,  a2,  a3,  a4,  a5,  a6,  a7,  a8,
                          a9,  a10, a11, a12, a13, a14, a15, a16, a17,
                          a18, a19, a20, a21, a22, a23, a24, a25, a26,
                          a27, a28, a29, a30, a31, a32, a33, a34, a35};
  if (!is_carrier_local(self) || !is_carrier_local(a0) ||
      !is_carrier_local(a1) || (*env)->IsSameObject(env, a0, a1)) {
    return JNI_FALSE;
  }

  for (unsigned i = 2; i < sizeof refs / sizeof *refs; i++) {
    if (!is_carrier_local(refs[i]) || (!vm_handles && refs[i] == refs[i - 2]) ||
        !(*env)->IsSameObject(env, refs[i], refs[i % 2])) {
      return JNI_FALSE;
    }
  }
  saved_reference = a35;
  return JNI_TRUE;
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
  if (!is_carrier_local(cls) || !is_carrier_local(last)) {
    return JNI_ERR;
  }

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

static jobject JNICALL echo_for_load(JNIEnv *env, jclass cls, jobject value) {
  (void)cls;
  return (*env)->NewLocalRef(env, value);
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
      {"echoForLoad", "(Ljava/lang/Object;)Ljava/lang/Object;", echo_for_load},
  };
  if ((*env)->RegisterNatives(env, methods, natives,
                              sizeof natives / sizeof natives[0]) != JNI_OK) {
    return JNI_ERR;
  }

  jclass payload = (*env)->FindClass(env, "probe/borrowed/Payload");
  jmethodID descriptor = payload ? (*env)->GetStaticMethodID(
                                       env, payload, "reportDescriptor", "()I")
                                 : NULL;
  if (!descriptor) {
    return JNI_ERR;
  }
  jmethodID mode = (*env)->GetStaticMethodID(env, payload, "guestJniMode", "()I");
  if (!mode) return JNI_ERR;
  jint selected = (*env)->CallStaticIntMethod(env, payload, mode);
  if ((*env)->ExceptionCheck(env)) return JNI_ERR;
  vm_handles = selected == 17;
  if (selected >= 16) {
    jmethodID matches = (*env)->GetStaticMethodID(env, payload, "matchesHostEnv", "(J)Z");
    if (!matches) return JNI_ERR;
    jboolean same = (*env)->CallStaticBooleanMethod(env, payload, matches,
                                                    (jlong)(uintptr_t)env);
    if ((*env)->ExceptionCheck(env) || !same) return JNI_ERR;
  }
  /* A mistaken OnUnload during rollback must still reach the unload witness. */
  report = (*env)->CallStaticIntMethodA(env, payload, descriptor, NULL);
  if ((*env)->ExceptionCheck(env) || report < 0) {
    return JNI_ERR;
  }

  jmethodID verify =
      (*env)->GetStaticMethodID(env, methods, "verifyOnLoad", "()V");
  if (!verify) {
    return JNI_ERR;
  }
  (*env)->CallStaticVoidMethodA(env, methods, verify, NULL);
  if ((*env)->ExceptionCheck(env)) {
    /* The pending exception must reject even a supported version. */
    return JNI_VERSION_1_6;
  }

  jmethodID on_load = (*env)->GetStaticMethodID(env, payload, "onLoad", "()I");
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
