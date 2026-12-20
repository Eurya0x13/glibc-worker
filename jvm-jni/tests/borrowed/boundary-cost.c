#define _GNU_SOURCE
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static _Thread_local volatile jint tls_value;
static JavaVM *vm;
static jmethodID callback, worker_callback;
static jmethodID widen, increment, identity;
static jfieldID field_value, output_position;
static jfieldID static_number;
static jobject worker_receiver, worker_group;
static jmethodID worker_environment;
static pthread_t worker;
static int worker_started;
static jboolean (JNICALL *carrier_same)(JNIEnv *, jobject, jobject);
static jboolean (JNICALL *worker_same)(JNIEnv *, jobject, jobject);
static jlong worker_values[3];

#define BENCH(name) Java_probe_borrowed_BoundaryCost_##name

#ifdef GW_TEST_BOUNDARY_BINDINGS
#include "binding-targets.inc"

JNIEXPORT jint JNICALL BENCH(registerTargets)(JNIEnv *env, jclass cls,
                                              jclass owner, jboolean add) {
  (void)cls;
  const jint count = sizeof(targets) / sizeof(*targets);
  if (!owner) {
    return count;
  }
  return add ? (*env)->RegisterNatives(env, owner, targets, count)
             : (*env)->UnregisterNatives(env, owner);
}
#endif

#ifdef GW_TEST_BOUNDARY_MATRIX
#define C(expr) do { if (!(expr)) return __LINE__; } while (0)
#define E() C(!(*e)->ExceptionCheck(e))
#include "fixture_generated.inc"
#include "stack-arguments.inc"

/* Exercise both copy directions, including the word tails of 32-byte blocks.
   Skew the two endpoints independently. A first/last check alone misses a
   skipped or duplicated pair in the middle of a vectorized copy. */
static int check_int_copies(JNIEnv *e) {
  static const int lengths[] = {
      0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 255, 256, 257, 1023, 1024, 1025};
  enum { capacity = 1025 + 8 };
  _Alignas(16) jint data[capacity], result[capacity];
  for (int i = 0; i < capacity; ++i)
    data[i] = (jint)(UINT32_C(0x9e3779b9) * (i + 1));

  for (size_t k = 0; k < sizeof(lengths) / sizeof(*lengths); ++k) {
    int n = lengths[k];
    jintArray a = (*e)->NewIntArray(e, n);
    C(a);
    // The 8u empty path returns a sentinel without touching isCopy.
    // Later HotSpot versions explicitly clear it. Start opposite to the
    // expected nonempty result, and use a canary for the empty case.
    jboolean copy = n == 0 ? 0x5a : JNI_FALSE;
    jint *p = (*e)->GetIntArrayElements(e, a, &copy);
    C(p);
    /* HotSpot returns a non-dereferenceable sentinel for an empty array. */
    for (int i = 0; i < n; ++i) p[i] = data[i];
    (*e)->ReleaseIntArrayElements(e, a, p, 0);
    E();
    C(copy == (n ? JNI_TRUE : (*e)->GetVersion(e) == 0x00010008 ? 0x5a : JNI_FALSE));
    (*e)->GetIntArrayRegion(e, a, 0, n, result);
    E();
    C(!memcmp(result, data, n * sizeof(jint)));
    (*e)->DeleteLocalRef(e, a);

    for (int start = 1; start <= 4; ++start) {
      for (int offset = 1; offset <= 4; ++offset) {
        int size = start + n + 1;
        a = (*e)->NewIntArray(e, size);
        C(a);
        (*e)->SetIntArrayRegion(e, a, start, n, data + offset);
        E();
        p = (*e)->GetIntArrayElements(e, a, NULL);
        C(p);
        int valid = !memcmp(p + start, data + offset, n * sizeof(jint));
        for (int i = 0; i < start; ++i) valid &= p[i] == 0;
        valid &= p[size - 1] == 0;
        (*e)->ReleaseIntArrayElements(e, a, p, JNI_ABORT);
        E();
        C(valid);
        memset(result, 0xff, sizeof(result));
        (*e)->GetIntArrayRegion(e, a, start, n, result + offset);
        E();
        C(!memcmp(result + offset, data + offset, n * sizeof(jint)));
        C(result[offset - 1] == -1 && result[offset + n] == -1);
        (*e)->DeleteLocalRef(e, a);
      }
    }
  }
  return 0;
}

static jint JNICALL registered_echo(JNIEnv *env, jclass cls, jint value) {
  (void)env;
  (void)cls;
  return value + 31;
}

JNIEXPORT jint JNICALL BENCH(registerEcho)(JNIEnv *env, jclass cls,
                                           jclass owner, jboolean add) {
  (void)cls;
  JNINativeMethod method = {"echo", "(I)I", (void *)registered_echo};
  return add ? (*env)->RegisterNatives(env, owner, &method, 1)
             : (*env)->UnregisterNatives(env, owner);
}

JNIEXPORT jboolean JNICALL BENCH(checkVersions)(JNIEnv *env, jclass cls,
                                                jint expected) {
  (void)cls;
  JavaVM *machine = NULL;
  if ((*env)->GetJavaVM(env, &machine) != JNI_OK || !machine) return JNI_FALSE;
  const jint revisions[] = {JNI_VERSION_1_6, 0x00010008, 0x00090000, 0x000a0000,
                            0x00130000, 0x00140000, 0x00150000, 0x00180000};
  for (size_t i = 0; i < sizeof revisions / sizeof revisions[0]; ++i) {
    void *result = NULL;
    jint rc = (*machine)->GetEnv(machine, &result, revisions[i]);
    if (revisions[i] <= expected ? (rc != JNI_OK || result != env)
                                 : (rc != JNI_EVERSION || result != NULL)) {
      return JNI_FALSE;
    }
  }
  // Java release numbers 17 and 25 are not JNI revisions.
  void *result = NULL;
  return (*machine)->GetEnv(machine, &result, 0x00110000) == JNI_EVERSION &&
         (*machine)->GetEnv(machine, &result, 0x00190000) == JNI_EVERSION;
}

JNIEXPORT jlong JNICALL BENCH(utfLengthAsLong)(JNIEnv *env, jclass cls,
                                               jstring text) {
  (void)cls;
  if ((*env)->GetVersion(env) < 0x00180000) return -1;
  return ((jlong (*)(JNIEnv *, jstring))((void **)*env)[235])(env, text);
}

JNIEXPORT jobject JNICALL BENCH(classModule)(JNIEnv *env, jclass cls) {
  if ((*env)->GetVersion(env) < 0x00090000) {
    return NULL;
  }
  return ((jobject (*)(JNIEnv *, jclass))((void **)*env)[233])(env, cls);
}

static jobject construct_v(JNIEnv *e, jclass box, jmethodID ctor, ...) {
  va_list args;
  va_start(args, ctor);
  jobject result = (*e)->NewObjectV(e, box, ctor, args);
  va_end(args);
  return result;
}

JNIEXPORT jint JNICALL BENCH(checkMatrix)(JNIEnv *e, jclass cls) {
  (void)cls;
  int error = method_matrix(e);
  if (error) return error;
  error = fields_arrays(e);
  if (error) return error;
  error = check_int_copies(e);
  if (error) return error;
  /* The shared matrix already constructs a Child with NewObject. Check
     both remaining constructor forms with mixed and promoted arguments. */
  jclass box = (*e)->FindClass(e, "conformance/Box");
  C(box);
  jmethodID ctor = (*e)->GetMethodID(e, box, "<init>", "(ZBCSIJFDLjava/lang/Object;)V");
  C(ctor);
  jfieldID value = (*e)->GetFieldID(e, box, "l", "Ljava/lang/Object;");
  C(value);
  jvalue args[] = {{.z = JNI_TRUE}, {.b = -7}, {.c = 0x4e2d}, {.s = -2000},
                   {.i = 12345}, {.j = INT64_C(0x123456789abc)}, {.f = 1.25f},
                   {.d = 2.5}, {.l = box}};
  jobject first = (*e)->NewObjectA(e, box, ctor, args);
  E();
  C(first);
  jobject second = construct_v(e, box, ctor, JNI_TRUE, -7, 0x4e2d, -2000, 12345,
                               INT64_C(0x123456789abc), 1.25, 2.5, first);
  E();
  C(second);
  C((*e)->IsSameObject(e, (*e)->GetObjectField(e, first, value), box));
  C((*e)->IsSameObject(e, (*e)->GetObjectField(e, second, value), first));
  return 0;
}
#undef E
#undef C
#endif

JNIEXPORT jboolean JNICALL BENCH(monitorPair)(JNIEnv *env, jclass cls,
                                              jobject lock, jboolean fail) {
  (void)cls;
  if ((*env)->MonitorEnter(env, lock) != JNI_OK) {
    return JNI_FALSE;
  }
  if (fail) {
    jclass error = (*env)->FindClass(env, "java/lang/IllegalArgumentException");
    if (error) {
      (*env)->ThrowNew(env, error, "monitor");
    }
  }
  return (*env)->MonitorExit(env, lock) == JNI_OK;
}

JNIEXPORT jthrowable JNICALL BENCH(capture)(JNIEnv *env, jclass cls,
                                            jthrowable marker) {
  (void)cls;
  if ((*env)->Throw(env, marker) != JNI_OK) {
    return NULL;
  }
  jthrowable result = (*env)->ExceptionOccurred(env);
  (*env)->ExceptionClear(env);
  return result;
}

JNIEXPORT jboolean JNICALL BENCH(initializeCalls)(JNIEnv *env, jclass cls) {
  widen = (*env)->GetStaticMethodID(env, cls, "widen", "(I)J");
  if (!widen) return JNI_FALSE;
  increment = (*env)->GetMethodID(env, cls, "increment", "(I)I");
  if (!increment) return JNI_FALSE;
  identity = (*env)->GetMethodID(env, cls, "identity", "(Ljava/lang/Object;)Ljava/lang/Object;");
  return identity != NULL;
}

JNIEXPORT jlong JNICALL BENCH(staticCall)(JNIEnv *env, jclass cls, jint value) {
  jvalue arg = {.i = value};
  return (*env)->CallStaticLongMethodA(env, cls, widen, &arg);
}

static jlong static_long_v(JNIEnv *env, jclass cls, jmethodID method, ...) {
  va_list args;
  va_start(args, method);
  jlong result = (*env)->CallStaticLongMethodV(env, cls, method, args);
  va_end(args);
  return result;
}

JNIEXPORT jlong JNICALL BENCH(staticCallV)(JNIEnv *env, jclass cls, jint value) {
  return static_long_v(env, cls, widen, value);
}

JNIEXPORT jint JNICALL BENCH(varargCall)(JNIEnv *env, jobject self, jint value) {
  return (*env)->CallIntMethod(env, self, increment, value);
}

JNIEXPORT jobject JNICALL BENCH(nonvirtualCall)(JNIEnv *env, jobject self,
                                                jclass owner, jobject value) {
  jvalue arg = {.l = value};
  return (*env)->CallNonvirtualObjectMethodA(env, self, owner, identity, &arg);
}

JNIEXPORT jboolean JNICALL BENCH(virtualThread)(JNIEnv *env, jclass cls, jobject thread) {
  (void)cls;
  if ((*env)->GetVersion(env) < 0x00130000) return JNI_FALSE;
  return ((jboolean (*)(JNIEnv *, jobject))((void **)*env)[234])(env, thread);
}

static jobject invoke_v(JNIEnv *env, jobject self, jmethodID method, ...) {
  va_list args;
  va_start(args, method);
  jobject result = (*env)->CallObjectMethodV(env, self, method, args);
  va_end(args);
  return result;
}

JNIEXPORT jboolean JNICALL BENCH(verifyInvocations)(JNIEnv *env, jobject self,
                                                   jobject value) {
  jclass cls = (*env)->GetObjectClass(env, self);
  if (!cls) return JNI_FALSE;
  // Exercise each ARM64 argument/return class, including FP-only setters.
#define CHECK_FIELD(Name, Type, Descriptor, Value)                             \
  do {                                                                        \
    jfieldID id = (*env)->GetFieldID(env, cls, "test" #Name, Descriptor);      \
    if (!id) return JNI_FALSE;                                                \
    (*env)->Set##Name##Field(env, self, id, (Type)(Value));                    \
    if ((*env)->Get##Name##Field(env, self, id) != (Type)(Value))              \
      return JNI_FALSE;                                                       \
  } while (0)
  CHECK_FIELD(Boolean, jboolean, "Z", JNI_TRUE);
  CHECK_FIELD(Byte, jbyte, "B", -117);
  CHECK_FIELD(Char, jchar, "C", 0xfffe);
  CHECK_FIELD(Short, jshort, "S", -30123);
  CHECK_FIELD(Int, jint, "I", -987654);
  CHECK_FIELD(Long, jlong, "J", INT64_C(0x123456789abcdef));
  CHECK_FIELD(Float, jfloat, "F", -3.125f);
  CHECK_FIELD(Double, jdouble, "D", 0x1.0000000000001p0);
#undef CHECK_FIELD
  jmethodID mid = (*env)->GetMethodID(env, cls, "mixedCallback",
                                     "(JLjava/lang/Object;DI)Ljava/lang/Object;");
  if (!mid) return JNI_FALSE;
  jobject member = (*env)->ToReflectedMethod(env, cls, mid, JNI_FALSE);
  if (!member) return JNI_FALSE;
  jmethodID reflected = (*env)->FromReflectedMethod(env, member);
  if (!reflected) return JNI_FALSE;
  jlong wide = INT64_C(0x123456789abcdef);
  jobject a = (*env)->CallObjectMethod(env, self, mid, wide, value, -2.25, -777);
  if ((*env)->ExceptionCheck(env) || !(*env)->IsSameObject(env, a, value)) return JNI_FALSE;
  jobject b = invoke_v(env, self, reflected, wide, value, -2.25, -777);
  if ((*env)->ExceptionCheck(env) || !(*env)->IsSameObject(env, b, value)) return JNI_FALSE;
  jvalue mixed[] = {{.j = wide}, {.l = value}, {.d = -2.25}, {.i = -777}};
  jobject other = (*env)->CallNonvirtualObjectMethodA(env, self, cls, mid, mixed);
  if ((*env)->ExceptionCheck(env) || !(*env)->IsSameObject(env, other, value)) return JNI_FALSE;

  jmethodID many = (*env)->GetStaticMethodID(
      env, cls, "longCallback", "(ZBCSIJFDLjava/lang/Object;IIIIIIII)J");
  if (!many) return JNI_FALSE;
  jvalue args[] = {{.z = JNI_TRUE}, {.b = -119}, {.c = 0xffee}, {.s = -31000},
                   {.i = -777}, {.j = wide}, {.f = 0.125f}, {.d = -2.25},
                   {.l = value}, {.i = 0}, {.i = 1}, {.i = 2}, {.i = 3},
                   {.i = 4}, {.i = 5}, {.i = 6}, {.i = 7}};
  jlong result = (*env)->CallStaticLongMethodA(env, cls, many, args);
  if ((*env)->ExceptionCheck(env) || result != wide) return JNI_FALSE;
  result = static_long_v(env, cls, many, JNI_TRUE, -119, 0xffee, -31000, -777,
                         wide, 0.125, -2.25, value, 0, 1, 2, 3, 4, 5, 6, 7);
  if ((*env)->ExceptionCheck(env) || result != wide) return JNI_FALSE;
  result = (*env)->CallStaticLongMethod(env, cls, many, JNI_TRUE, -119, 0xffee,
                                        -31000, -777, wide, 0.125, -2.25, value,
                                        0, 1, 2, 3, 4, 5, 6, 7);
  return !(*env)->ExceptionCheck(env) && result == wide;
}

JNIEXPORT jobject JNICALL BENCH(echoTail)(JNIEnv *env, jclass cls, jobject first,
                                         jlong wide, jobject absent, jint value,
                                         jbyteArray bytes, jobject last) {
  if (!cls || !first || absent || value != -7 || wide != INT64_C(0x123456789abcdef)
      || !bytes || (*env)->GetArrayLength(env, bytes) != 1) return first;
  return last;
}

JNIEXPORT jdouble JNICALL BENCH(registerMix)(
    JNIEnv *env, jobject self, jint i, jfloat a, jdouble b, jobject value,
    jfloat c, jlong wide, jdouble d, jfloat e, jdouble f, jint j, jfloat g,
    jdouble h, jobject absent, jobject last) {
  if (!self || i != -5 || a != 1.5f || b != -2.25 || !value || c != 3.125f ||
      wide != INT64_C(0x123456789abcdef) || d != -4.5 || e != 5.25f ||
      f != -6.75 || j != -9 || g != 7.125f || h != -8.875 || absent ||
      !(*env)->IsSameObject(env, value, last)) return 0;
  return 0x1.0000000000001p0;
}

JNIEXPORT jlong JNICALL BENCH(stackWord)(JNIEnv *env, jclass cls, jint a, jint b,
                                         jint c, jint d, jint e, jint f, jlong last) {
  (void)env;
  return cls && a == 1 && b == 2 && c == 3 && d == 4 && e == 5 && f == 6 ? last : 0;
}

JNIEXPORT jobject JNICALL BENCH(stackLocked)(
    JNIEnv *env, jclass cls, jint a, jint b, jint c, jint d, jint e, jint f,
    jobject last, jthrowable pending) {
  if (!cls || a != 1 || b != 2 || c != 3 || d != 4 || e != 5 || f != 6) return NULL;
  jmethodID callback = (*env)->GetStaticMethodID(env, cls, "lockedCallback", "()V");
  if (!callback) return NULL;
  (*env)->CallStaticVoidMethod(env, cls, callback);
  if ((*env)->ExceptionCheck(env)) return NULL;
  if (pending) {
    (*env)->Throw(env, pending);
    return NULL;
  }
  return last;
}

JNIEXPORT jdouble JNICALL BENCH(stackDouble)(
    JNIEnv *env, jclass cls, jdouble a, jdouble b, jdouble c, jdouble d, jdouble e,
    jdouble f, jdouble g, jdouble h, jdouble last) {
  (void)env;
  return cls && a == 1 && b == 2 && c == 3 && d == 4 && e == 5 && f == 6 &&
                 g == 7 && h == 8
             ? last
             : -1;
}

JNIEXPORT jobject JNICALL BENCH(stackMix)(
    JNIEnv *env, jclass cls, jint a, jint b, jint c, jint d, jint e, jint f,
    jfloat g, jdouble h, jfloat i, jdouble j, jfloat k, jdouble l, jfloat m, jdouble n,
    jint depth, jfloat fraction, jobject absent, jlong wide, jchar ch, jdouble exact,
    jboolean flag, jbyte small, jshort signed_value, jobject value, jthrowable failure) {
  if (!cls || a != 1 || b != 2 || c != 3 || d != 4 || e != 5 || f != 6 ||
      g != 1 || h != 2 || i != 3 || j != 4 || k != 5 || l != 6 || m != 7 || n != 8 ||
      depth < 0 || depth > 4 || fraction != -1.25f || absent ||
      wide != INT64_C(0x123456789abcdef) || ch != 0xffef || exact != 0x1.0000000000001p0 ||
      flag != JNI_TRUE || small != -5 || signed_value != -270) {
    return cls;
  }
  if (depth) {
    jmethodID callback = (*env)->GetStaticMethodID(env, cls, "stackCallback", "(I)V");
    if (!callback) return NULL;
    (*env)->CallStaticVoidMethod(env, cls, callback, depth - 1);
    if ((*env)->ExceptionCheck(env)) return NULL;
  }
  if (failure) {
    (*env)->Throw(env, failure);
    return NULL;
  }
  return value;
}

JNIEXPORT jboolean JNICALL BENCH(verifyCritical)(JNIEnv *env, jobject self,
                                                jbyteArray source,
                                                jbyteArray destination) {
  (void)self;
  jsize len = (*env)->GetArrayLength(env, source);
  if (len < 1 || len != (*env)->GetArrayLength(env, destination)) return JNI_FALSE;
  jboolean src_copy = 2, dst_copy = 2;
  jbyte *src = (*env)->GetPrimitiveArrayCritical(env, source, &src_copy);
  if (!src) return JNI_FALSE;
  jbyte *dst = (*env)->GetPrimitiveArrayCritical(env, destination, &dst_copy);
  int acquired = dst != NULL;
  if (dst) {
    dst[0] = src[0];
    dst[len - 1] = src[len - 1];
    (*env)->ReleasePrimitiveArrayCritical(env, destination, dst, 0);
  }
  (*env)->ReleasePrimitiveArrayCritical(env, source, src, JNI_ABORT);
  return acquired && src_copy <= JNI_TRUE && dst_copy <= JNI_TRUE;
}

JNIEXPORT jlong JNICALL BENCH(environment)(JNIEnv *env, jclass cls) {
  (void)cls;
  JavaVM *machine = NULL;
  void *current = NULL;
  JNIEnv *attached = NULL;
  if ((*env)->GetJavaVM(env, &machine) != JNI_OK || !machine ||
      (*machine)->GetEnv(machine, &current, JNI_VERSION_1_6) != JNI_OK ||
      current != env ||
      (*machine)->AttachCurrentThread(machine, &attached, NULL) != JNI_OK ||
      attached != env) {
    return 0;
  }
  attached = NULL;
  if ((*machine)->AttachCurrentThreadAsDaemon(machine, &attached, NULL) != JNI_OK ||
      attached != env) {
    return 0;
  }
  return (jlong)(uintptr_t)env;
}

/* Capture bits while the local is live. Never turn the result back into a
   reference. The native frame owns and retires the optional copy. */
JNIEXPORT jlong JNICALL BENCH(handleBits)(JNIEnv *env, jobject self,
                                         jboolean copy) {
  jobject ref = copy ? (*env)->NewLocalRef(env, self) : self;
  return (jlong)(uintptr_t)ref;
}

JNIEXPORT jobject JNICALL BENCH(roundTripHandles)(JNIEnv *env, jobject self,
                                                 jobject value) {
  jboolean (JNICALL *same)(JNIEnv *, jobject, jobject) = (*env)->IsSameObject;
  jclass cls = (*env)->GetObjectClass(env, self);
  if (!cls) return NULL;
  jmethodID callback_id = (*env)->GetMethodID(
      env, cls, "handleCallback", "(Ljava/lang/Object;)Ljava/lang/Object;");
  if (!callback_id || (*env)->PushLocalFrame(env, 8) != JNI_OK) return NULL;
  jobject result = NULL;
  jobject global = (*env)->NewGlobalRef(env, value);
  jweak weak = global ? (*env)->NewWeakGlobalRef(env, value) : NULL;
  if (weak) {
    jvalue args[] = {{.l = global}};
    jobject returned = (*env)->CallObjectMethodA(env, self, callback_id, args);
    if (!(*env)->ExceptionCheck(env) && returned &&
        same(env, value, returned) && same(env, weak, global) &&
        !same(env, self, returned)) {
      result = returned;
    }
    (*env)->DeleteWeakGlobalRef(env, weak);
  }
  if (global) (*env)->DeleteGlobalRef(env, global);
  return (*env)->PopLocalFrame(env, result);
}

JNIEXPORT jint JNICALL BENCH(threadId)(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return (jint)gettid();
}

JNIEXPORT jint JNICALL BENCH(scalar)(JNIEnv *env, jclass cls, jint value) {
  (void)env;
  (void)cls;
  return value + 1;
}

JNIEXPORT jint JNICALL BENCH(scalarLong)(JNIEnv *env, jclass cls, jlong value) {
  (void)env;
  (void)cls;
  return (jint)(value >> 32) + 1;
}

JNIEXPORT jdouble JNICALL BENCH(fraction)(JNIEnv *env, jclass cls,
                                          jdouble value) {
  (void)env;
  (void)cls;
  return value + 1.0;
}

JNIEXPORT jlong JNICALL BENCH(mixed)(JNIEnv *env, jclass cls, jint value,
                                     jlong number, jfloat weight,
                                     jdouble offset, jlong address,
                                     jobject reference) {
  (void)env;
  (void)cls;
  return value + number + (jlong)weight + (jlong)offset +
         (address != 0 && reference != NULL);
}

JNIEXPORT jboolean JNICALL BENCH(reference)(JNIEnv *env, jclass cls,
                                            jobject value) {
  (void)cls;
  return (*env)->IsSameObject(env, value, value);
}

JNIEXPORT jint JNICALL BENCH(array)(JNIEnv *env, jclass cls, jbyteArray source,
                                    jint size) {
  (void)cls;
  jbyte bytes[4096];
  if (size < 0 || size > (jint)sizeof bytes) {
    return -1;
  }
  (*env)->GetByteArrayRegion(env, source, 0, size, bytes);
  return size ? bytes[0] + bytes[size - 1] : 0;
}

JNIEXPORT jint JNICALL BENCH(elements)(JNIEnv *env, jclass cls,
                                       jbyteArray src) {
  (void)cls;
  jbyte *p = (*env)->GetByteArrayElements(env, src, NULL);
  if (!p) {
    return -1;
  }
  jint result = p[0] + p[127];
  (*env)->ReleaseByteArrayElements(env, src, p, JNI_ABORT);
  return result;
}

JNIEXPORT jlong JNICALL BENCH(address)(JNIEnv *env, jclass cls,
                                       jobject buffer) {
  (void)cls;
  return (jlong)(uintptr_t)(*env)->GetDirectBufferAddress(env, buffer);
}

JNIEXPORT jint JNICALL BENCH(tls)(JNIEnv *env, jclass cls, jint value) {
  (void)env;
  (void)cls;
  tls_value = value;
  return tls_value + 1;
}

JNIEXPORT jint JNICALL BENCH(version)(JNIEnv *env, jclass cls) {
  (void)cls;
  return (*env)->GetVersion(env);
}

JNIEXPORT jboolean JNICALL BENCH(exceptionPending)(JNIEnv *env, jclass cls) {
  (void)cls;
  return (*env)->ExceptionCheck(env);
}

JNIEXPORT jint JNICALL BENCH(localFrame)(JNIEnv *env, jclass cls, jint value) {
  (void)cls;
  if ((*env)->PushLocalFrame(env, 512) != JNI_OK) {
    return 0;
  }
  (*env)->PopLocalFrame(env, NULL);
  return value + 1;
}

JNIEXPORT jlong JNICALL BENCH(readField)(JNIEnv *env, jobject self) {
  return (*env)->GetLongField(env, self, field_value);
}

JNIEXPORT void JNICALL BENCH(writeField)(JNIEnv *env, jobject self,
                                         jlong value) {
  (*env)->SetLongField(env, self, field_value, value);
}

JNIEXPORT jboolean JNICALL BENCH(initializeData)(JNIEnv *env, jclass cls) {
  static_number = (*env)->GetStaticFieldID(env, cls, "staticNumber", "I");
  return static_number != NULL;
}

JNIEXPORT jint JNICALL BENCH(readStatic)(JNIEnv *env, jclass cls) {
  return (*env)->GetStaticIntField(env, cls, static_number);
}

JNIEXPORT void JNICALL BENCH(writeStatic)(JNIEnv *env, jclass cls, jint value) {
  (*env)->SetStaticIntField(env, cls, static_number, value);
}

JNIEXPORT jint JNICALL BENCH(readRegion)(JNIEnv *env, jclass cls, jintArray src) {
  (void)cls;
  jint value = 0;
  (*env)->GetIntArrayRegion(env, src, 0, 1, &value);
  return value;
}

JNIEXPORT void JNICALL BENCH(writeRegion)(JNIEnv *env, jclass cls, jintArray dst,
                                          jint value) {
  (void)cls;
  (*env)->SetIntArrayRegion(env, dst, 1, 1, &value);
}

/* Passing the owner keeps the direct buffer alive on Java 8 without timing
   GetDirectBufferAddress on each invocation. The probe always uses n >= 2. */
JNIEXPORT jint JNICALL BENCH(getInts)(JNIEnv *env, jclass cls, jintArray src,
                                      jint start, jint n, jobject owner, jlong address) {
  (void)cls;
  (void)owner;
  jint *p = (jint *)(uintptr_t)address;
  (*env)->GetIntArrayRegion(env, src, start, n, p);
  return (jint)((uint32_t)p[0] + (uint32_t)p[n - 1]);
}

JNIEXPORT void JNICALL BENCH(setInts)(JNIEnv *env, jclass cls, jintArray dst,
                                      jint start, jint n, jobject owner, jlong address,
                                      jint value) {
  (void)cls;
  (void)owner;
  jint *p = (jint *)(uintptr_t)address;
  p[n - 1] = value;
  (*env)->SetIntArrayRegion(env, dst, start, n, p);
}

JNIEXPORT void JNICALL BENCH(recommitInts)(JNIEnv *env, jclass cls, jintArray array,
                                           jlong pointer) {
  (void)cls;
  (*env)->ReleaseIntArrayElements(env, array, (jint *)(uintptr_t)pointer, JNI_COMMIT);
}

JNIEXPORT jint JNICALL BENCH(intElements)(JNIEnv *env, jclass cls, jintArray src) {
  (void)cls;
  jint *values = (*env)->GetIntArrayElements(env, src, NULL);
  if (!values) return 0;
  jint value = values[0];
  (*env)->ReleaseIntArrayElements(env, src, values, JNI_ABORT);
  return value;
}

JNIEXPORT jboolean JNICALL BENCH(editInts)(JNIEnv *env, jclass cls, jintArray dst,
                                           jint last, jint value) {
  (void)cls;
  jboolean copy = JNI_FALSE;
  jint *values = (*env)->GetIntArrayElements(env, dst, &copy);
  if (!values) return JNI_FALSE;
  values[last] = value;
  (*env)->ReleaseIntArrayElements(env, dst, values, 0);
  /* The target HotSpot always copies nonempty arrays. */
  return copy;
}

JNIEXPORT jlong JNICALL BENCH(holdInts)(JNIEnv *env, jclass cls, jintArray array,
                                        jint value) {
  (void)cls;
  jsize last = (*env)->GetArrayLength(env, array) - 1;
  if (last < 1) {
    return 0;
  }
  jboolean copy = JNI_FALSE;
  jint *p = (*env)->GetIntArrayElements(env, array, &copy);
  if (!p) return 0;
  if (!copy) {
    (*env)->ReleaseIntArrayElements(env, array, p, JNI_ABORT);
    return 0;
  }
  p[0] = value;
  p[last] = ~value;
  (*env)->ReleaseIntArrayElements(env, array, p, JNI_COMMIT);
  p[0] = -value;
  p[last] = ~(-value);
  return (jlong)(uintptr_t)p;
}

JNIEXPORT jint JNICALL BENCH(returnInts)(JNIEnv *env, jclass cls, jintArray array,
                                         jlong pointer, jboolean abort,
                                         jthrowable pending) {
  (void)cls;
  jint *p = (jint *)(uintptr_t)pointer;
  jsize last = (*env)->GetArrayLength(env, array) - 1;
  jint value = p[last] == ~p[0] ? p[0] : 0;
  if (pending) (*env)->Throw(env, pending);
  (*env)->ReleaseIntArrayElements(env, array, p, abort ? JNI_ABORT : 0);
  return value;
}

JNIEXPORT jobject JNICALL BENCH(readObject)(JNIEnv *env, jclass cls,
                                            jobjectArray src) {
  (void)cls;
  return (*env)->GetObjectArrayElement(env, src, 0);
}

JNIEXPORT void JNICALL BENCH(writeObject)(JNIEnv *env, jclass cls,
                                          jobjectArray dst, jobject value) {
  (void)cls;
  (*env)->SetObjectArrayElement(env, dst, 1, value);
}

JNIEXPORT jint JNICALL BENCH(textLength)(JNIEnv *env, jclass cls, jstring text) {
  (void)cls;
  return (*env)->GetStringLength(env, text);
}

JNIEXPORT jint JNICALL BENCH(textBytes)(JNIEnv *env, jclass cls, jstring text) {
  (void)cls;
  return (*env)->GetStringUTFLength(env, text);
}

JNIEXPORT jint JNICALL BENCH(textRegion)(JNIEnv *env, jclass cls, jstring text) {
  (void)cls;
  jchar value = 0;
  (*env)->GetStringRegion(env, text, 2, 1, &value);
  return value;
}

JNIEXPORT jint JNICALL BENCH(textChars)(JNIEnv *env, jclass cls, jstring text) {
  (void)cls;
  jboolean copy = JNI_FALSE;
  const jchar *p = (*env)->GetStringChars(env, text, &copy);
  if (!p) return -1;
  jchar value = p[2];
  (*env)->ReleaseStringChars(env, text, p);
  return value;
}

JNIEXPORT jint JNICALL BENCH(textCritical)(JNIEnv *env, jclass cls, jstring text) {
  (void)cls;
  jboolean copy = JNI_FALSE;
  const jchar *p = (*env)->GetStringCritical(env, text, &copy);
  if (!p) return -1;
  jchar value = p[2];
  (*env)->ReleaseStringCritical(env, text, p);
  return value;
}

/* A, a modified UTF-8 NUL and U+4E2D. */
static const char modified_text[] = "A\xc0\x80\xe4\xb8\xad";

JNIEXPORT jboolean JNICALL BENCH(textUtf)(JNIEnv *env, jclass cls, jstring text) {
  (void)cls;
  const char *p = (*env)->GetStringUTFChars(env, text, NULL);
  if (!p) return JNI_FALSE;
  int equal = !memcmp(p, modified_text, sizeof modified_text - 1);
  (*env)->ReleaseStringUTFChars(env, text, p);
  return equal;
}

JNIEXPORT jstring JNICALL BENCH(makeText)(JNIEnv *env, jclass cls) {
  (void)cls;
  return (*env)->NewStringUTF(env, modified_text);
}

JNIEXPORT jint JNICALL BENCH(referenceKind)(JNIEnv *env, jclass cls, jobject obj,
                                            jboolean weak) {
  (void)cls;
  jobject ref = weak ? (*env)->NewWeakGlobalRef(env, obj) : (*env)->NewGlobalRef(env, obj);
  if (!ref) return -1;
  jint kind = (*env)->GetObjectRefType(env, ref);
  if (weak) {
    (*env)->DeleteWeakGlobalRef(env, ref);
  } else {
    (*env)->DeleteGlobalRef(env, ref);
  }
  return kind;
}

JNIEXPORT jclass JNICALL BENCH(stringClass)(JNIEnv *env, jclass cls) {
  (void)cls;
  return (*env)->FindClass(env, "java/lang/String");
}

JNIEXPORT jboolean JNICALL BENCH(isString)(JNIEnv *env, jclass cls, jobject value,
                                           jclass type) {
  (void)cls;
  return (*env)->IsInstanceOf(env, value, type);
}

JNIEXPORT jbyteArray JNICALL BENCH(makeBytes)(JNIEnv *env, jclass cls, jint size) {
  (void)cls;
  return (*env)->NewByteArray(env, size);
}

/* Mirror the reverse JNI calls in a streaming codec without timing the
 * compressor. No field access or Java callback while arrays are pinned. */
JNIEXPORT jint JNICALL BENCH(criticalPair)(JNIEnv *env, jobject self,
                                           jbyteArray source, jbyteArray dest,
                                           jboolean positions) {
  jlong in = 0, out = 0;
  if (positions) {
    in = (*env)->GetLongField(env, self, field_value);
    out = (*env)->GetLongField(env, self, output_position);
  }
  jbyte *src = (*env)->GetPrimitiveArrayCritical(env, source, NULL);
  if (!src) return -1;
  jbyte *dst = (*env)->GetPrimitiveArrayCritical(env, dest, NULL);
  if (!dst) {
    (*env)->ReleasePrimitiveArrayCritical(env, source, src, JNI_ABORT);
    return -1;
  }
  jint result = dst[0] = src[0];
  (*env)->ReleasePrimitiveArrayCritical(env, dest, dst, 0);
  (*env)->ReleasePrimitiveArrayCritical(env, source, src, JNI_ABORT);
  if (positions) {
    (*env)->SetLongField(env, self, field_value, in + 1);
    (*env)->SetLongField(env, self, output_position, out + 1);
  }
  return result;
}

JNIEXPORT jboolean JNICALL BENCH(initialize)(JNIEnv *env, jobject self) {
  jclass cls = (*env)->GetObjectClass(env, self);
  if (!cls) {
    return JNI_FALSE;
  }
  callback = (*env)->GetMethodID(env, cls, "callback", "(I)I");
  worker_callback =
      callback ? (*env)->GetMethodID(env, cls, "workerCallback", "(I)I") : NULL;
  if (worker_callback) {
    field_value = (*env)->GetFieldID(env, cls, "fieldValue", "J");
    if (field_value) {
      output_position = (*env)->GetFieldID(env, cls, "outputPosition", "J");
    }
  }
  (*env)->DeleteLocalRef(env, cls);
  return field_value && output_position && (*env)->GetJavaVM(env, &vm) == JNI_OK;
}

JNIEXPORT jint JNICALL BENCH(reenter)(JNIEnv *env, jobject self, jint depth) {
  if (!depth) {
    return 1;
  }
  jvalue args[] = {{.i = depth - 1}};
  jint value = (*env)->CallIntMethodA(env, self, callback, args);
  return value + 1;
}

static jlong now(clockid_t clock) {
  struct timespec stamp;
  return clock_gettime(clock, &stamp)
             ? -1
             : (jlong)stamp.tv_sec * 1000000000 + stamp.tv_nsec;
}

static int verify_attachment(int daemon) {
  void *current = (void *)vm;
  JNIEnv *env = NULL, *again = NULL;
  JavaVM *machine = NULL;
  JavaVMAttachArgs args = {
      .version = JNI_VERSION_1_6, .name = "gw-peer", .group = worker_group};
  if ((*vm)->GetEnv(vm, &current, JNI_VERSION_1_6) != JNI_EDETACHED || current)
    return 0;
  jint rc = daemon ? (*vm)->AttachCurrentThreadAsDaemon(vm, &env, &args)
                   : (*vm)->AttachCurrentThread(vm, &env, &args);
  if (rc != JNI_OK || !env) return 0;
  rc = daemon ? (*vm)->AttachCurrentThread(vm, &again, NULL)
              : (*vm)->AttachCurrentThreadAsDaemon(vm, &again, NULL);
  int ok = rc == JNI_OK && again == env &&
           (*vm)->GetEnv(vm, &current, JNI_VERSION_1_6) == JNI_OK && current == env &&
           (*env)->GetJavaVM(env, &machine) == JNI_OK && machine == vm;
  if (ok) {
    jvalue values[] = {{.j = (jlong)(uintptr_t)env}, {.z = (jboolean)daemon}};
    ok = (*env)->CallBooleanMethodA(env, worker_receiver, worker_environment, values);
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionDescribe(env);
      ok = 0;
    }
  }
  return (*vm)->DetachCurrentThread(vm) == JNI_OK && ok &&
         (*vm)->GetEnv(vm, &current, JNI_VERSION_1_6) == JNI_EDETACHED && !current;
}

static void *call_from_worker(void *unused) {
  (void)unused;
  if (worker_environment && (!verify_attachment(1) || !verify_attachment(0)))
    return NULL;
  JNIEnv *env;
  if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) {
    return NULL;
  }

  worker_same = (*env)->IsSameObject;
  if (!carrier_same(env, worker_receiver, worker_receiver)) {
    (*vm)->DetachCurrentThread(vm);
    return NULL;
  }
  jlong wall = now(CLOCK_MONOTONIC);
  jlong cpu = now(CLOCK_THREAD_CPUTIME_ID);
  jlong sum = 0;
  for (int i = 0; i < 1000; i++) {
    jvalue args[] = {{.i = i}};
    jint reply =
        (*env)->CallIntMethodA(env, worker_receiver, worker_callback, args);
    if ((*env)->ExceptionCheck(env) || reply != i + 1) {
      sum = -1;
      break;
    }
    sum += reply;
  }
  worker_values[0] = now(CLOCK_MONOTONIC) - wall;
  worker_values[1] = now(CLOCK_THREAD_CPUTIME_ID) - cpu;
  worker_values[2] = sum;
  if ((*vm)->DetachCurrentThread(vm) != JNI_OK) {
    worker_values[2] = -1;
  }
  return NULL;
}

JNIEXPORT jboolean JNICALL BENCH(startWorker)(JNIEnv *env, jobject self,
                                              jboolean verify, jobject group) {
  worker_environment = NULL;
  worker_group = NULL;
  if (verify) {
    jclass cls = (*env)->GetObjectClass(env, self);
    if (!cls) return JNI_FALSE;
    worker_environment = (*env)->GetMethodID(env, cls, "workerEnvironment", "(JZ)Z");
    (*env)->DeleteLocalRef(env, cls);
    if (!worker_environment) return JNI_FALSE;
  }
  carrier_same = (*env)->IsSameObject;
  worker_same = NULL;
  worker_receiver = (*env)->NewGlobalRef(env, self);
  if (!worker_receiver) {
    return JNI_FALSE;
  }
  if (group) worker_group = (*env)->NewGlobalRef(env, group);
  if ((group && !worker_group) || pthread_create(&worker, NULL, call_from_worker, NULL)) {
    if (worker_group) (*env)->DeleteGlobalRef(env, worker_group);
    (*env)->DeleteGlobalRef(env, worker_receiver);
    return JNI_FALSE;
  }
  worker_started = 1;
  return JNI_TRUE;
}

JNIEXPORT jlongArray JNICALL BENCH(finishWorker)(JNIEnv *env, jobject self) {
  (void)self;
  if (!worker_started || pthread_join(worker, NULL)) {
    return NULL;
  }
  worker_started = 0;
  if (worker_group) (*env)->DeleteGlobalRef(env, worker_group);
  if (!worker_same || !worker_same(env, worker_receiver, self)) worker_values[2] = -1;
  (*env)->DeleteGlobalRef(env, worker_receiver);
  jlongArray result = (*env)->NewLongArray(env, 3);
  if (result) {
    (*env)->SetLongArrayRegion(env, result, 0, 3, worker_values);
  }
  return result;
}
