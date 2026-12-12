#define _GNU_SOURCE
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

static _Thread_local volatile jint tls_value;
static JavaVM *vm;
static jmethodID callback, worker_callback;
static jfieldID field_value, output_position;
static jobject worker_receiver;
static pthread_t worker;
static int worker_started;
static jlong worker_values[3];

#define BENCH(name) Java_probe_borrowed_BoundaryCost_##name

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

static void *call_from_worker(void *unused) {
  (void)unused;
  JNIEnv *env;
  if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) {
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

JNIEXPORT jboolean JNICALL BENCH(startWorker)(JNIEnv *env, jobject self) {
  worker_receiver = (*env)->NewGlobalRef(env, self);
  if (!worker_receiver) {
    return JNI_FALSE;
  }
  if (pthread_create(&worker, NULL, call_from_worker, NULL)) {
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
  (*env)->DeleteGlobalRef(env, worker_receiver);
  jlongArray result = (*env)->NewLongArray(env, 3);
  if (result) {
    (*env)->SetLongArrayRegion(env, result, 0, 3, worker_values);
  }
  return result;
}
