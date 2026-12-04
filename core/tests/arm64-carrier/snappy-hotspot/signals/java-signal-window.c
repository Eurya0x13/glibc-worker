#include "java-signal-window.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(_Atomic int) == sizeof(jint) && ATOMIC_INT_LOCK_FREE == 2,
               "Java and the signal handler share a lock-free phase word");

enum { ITERATIONS = 32 * 1024 * 1024 };

static const uint64_t seed = UINT64_C(0xe483dafa73c50691);

struct code_range {
  uintptr_t begin, end;
};

/* Modified by JVMTI callbacks in normal VM context. The signal handler
 * only records the PC; it never uses JVMTI or this lock. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
  jvmtiEnv *ti;
  jmethodID method;
  struct code_range *ranges;
  size_t count, capacity;
  int sealed, error;
} observer;

static void record_range(jvmtiEnv *ti, jmethodID method, uintptr_t begin,
                         jint size) {
  if (!begin || size <= 0 || (uintptr_t)size > UINTPTR_MAX - begin) {
    return;
  }

  pthread_mutex_lock(&lock);
  if (observer.ti == ti && observer.method == method && !observer.sealed &&
      !observer.error) {
    if (observer.count == observer.capacity) {
      size_t capacity = observer.capacity ? observer.capacity * 2 : 8;
      if (capacity < observer.capacity ||
          capacity > SIZE_MAX / sizeof *observer.ranges) {
        observer.error = EOVERFLOW;
      } else {
        void *next =
            realloc(observer.ranges, capacity * sizeof *observer.ranges);
        if (next) {
          observer.ranges = next;
          observer.capacity = capacity;
        } else {
          observer.error = ENOMEM;
        }
      }
    }
    if (!observer.error) {
      observer.ranges[observer.count++] =
          (struct code_range){begin, begin + (uintptr_t)size};
    }
  }
  pthread_mutex_unlock(&lock);
}

static void JNICALL compiled(jvmtiEnv *ti, jmethodID method, jint size,
                             const void *address, jint map_count,
                             const jvmtiAddrLocationMap *map,
                             const void *info) {
  (void)map_count;
  (void)map;
  (void)info;
  record_range(ti, method, (uintptr_t)address, size);
}

static void JNICALL interpreter(jvmtiEnv *ti, const char *name,
                                const void *address, jint size) {
  /* HotSpot publishes this runtime-generated blob under its queue name.
   * https://github.com/openjdk/jdk17u/blob/master/src/hotspot/share/interpreter/templateInterpreter.cpp
   */
  if (!strcmp(name, "Interpreter")) {
    record_range(ti, NULL, (uintptr_t)address, size);
  }
}

static void JNICALL unloaded(jvmtiEnv *ti, jmethodID method,
                             const void *address) {
  pthread_mutex_lock(&lock);
  if (observer.ti == ti && observer.method == method) {
    for (size_t i = 0; i < observer.count; ++i) {
      if (observer.ranges[i].begin == (uintptr_t)address) {
        observer.ranges[i].end = 0;
      }
    }
  }
  pthread_mutex_unlock(&lock);
}

static int configure_events(jvmtiEnv *ti, int interpreted, jvmtiEvent *event) {
  if (interpreted) {
    *event = JVMTI_EVENT_DYNAMIC_CODE_GENERATED;
    return 0;
  }

  const jvmtiCapabilities caps = {.can_generate_compiled_method_load_events =
                                      1};
  *event = JVMTI_EVENT_COMPILED_METHOD_LOAD;
  return (*ti)->AddCapabilities(ti, &caps) ||
                 (*ti)->SetEventNotificationMode(
                     ti, JVMTI_ENABLE, JVMTI_EVENT_COMPILED_METHOD_UNLOAD, NULL)
             ? ENOTSUP
             : 0;
}

static int observe(struct java_signal_window *window, int interpreted) {
  JavaVM *vm = NULL;
  JNIEnv *env = window->env;
  if ((*env)->GetJavaVM(env, &vm) != JNI_OK ||
      (*vm)->GetEnv(vm, (void **)&window->ti, JVMTI_VERSION_1_2) != JNI_OK) {
    return ENOTSUP;
  }

  jvmtiEnv *ti = window->ti;
  pthread_mutex_lock(&lock);
  if (observer.ti) {
    pthread_mutex_unlock(&lock);
    return EBUSY;
  }
  observer.ti = ti;
  observer.method = interpreted ? NULL : window->method;
  pthread_mutex_unlock(&lock);

  const jvmtiEventCallbacks callbacks = {.CompiledMethodLoad = compiled,
                                         .CompiledMethodUnload = unloaded,
                                         .DynamicCodeGenerated = interpreter};
  jvmtiEvent event;
  if ((*ti)->SetEventCallbacks(ti, &callbacks, sizeof callbacks) ||
      configure_events(ti, interpreted, &event) ||
      (*ti)->SetEventNotificationMode(ti, JVMTI_ENABLE, event, NULL)) {
    return ENOTSUP;
  }

  /* Include code generated before enabling these events. */
  if ((*ti)->GenerateEvents(ti, event)) {
    return EPROTO;
  }
  pthread_mutex_lock(&lock);
  observer.sealed = 1;
  int error = observer.error ? observer.error : observer.count ? 0 : ENOENT;
  pthread_mutex_unlock(&lock);
  return error;
}

static int warmup(struct java_signal_window *window) {
  JNIEnv *env = window->env;
  _Atomic int warm = 0;
  jobject temporary = (*env)->NewDirectByteBuffer(env, &warm, sizeof warm);
  if (!temporary || (*env)->ExceptionCheck(env)) {
    return ENOMEM;
  }

  jlong value = 1;
  for (int i = 0; i < 8192; ++i) {
    atomic_store(&warm, 0);
    value = (*env)->CallStaticLongMethod(env, window->type, window->method,
                                         temporary, 256, value);
    if ((*env)->ExceptionCheck(env)) {
      return EPROTO;
    }
  }
  (*env)->DeleteLocalRef(env, temporary);
  return 0;
}

int java_signal_prepare(struct java_signal_window *window, JNIEnv *env,
                        _Atomic int *phase, int interpreted) {
  window->env = env;
  window->type = (*env)->FindClass(env, "probe/snappy/SignalWindow");
  if (!window->type || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  window->method = (*env)->GetStaticMethodID(env, window->type, "run",
                                             "(Ljava/nio/ByteBuffer;IJ)J");
  if (!window->method || (*env)->ExceptionCheck(env)) {
    return ENOENT;
  }
  window->control = (*env)->NewDirectByteBuffer(env, phase, sizeof *phase);
  if (!window->control || (*env)->ExceptionCheck(env)) {
    return ENOMEM;
  }

  int error = warmup(window);
  return error ? error : observe(window, interpreted);
}

int java_signal_execute(const struct java_signal_window *window,
                        uint64_t *checksum) {
  JNIEnv *env = window->env;
  jlong value =
      (*env)->CallStaticLongMethod(env, window->type, window->method,
                                   window->control, ITERATIONS, (jlong)seed);
  if ((*env)->ExceptionCheck(env)) {
    return EPROTO;
  }

  uint64_t expected = seed;
  for (int i = 0; i < ITERATIONS; ++i) {
    expected = (expected ^ (expected >> 23)) * UINT64_C(0x2545f4914f6cdd1d) + i;
  }
  *checksum = (uint64_t)value;
  return *checksum == expected ? 0 : EPROTO;
}

int java_signal_finish(struct java_signal_window *window, uintptr_t pc,
                       struct java_signal_evidence *evidence) {
  pthread_mutex_lock(&lock);
  int error = ENOENT;
  if (window->ti && observer.ti == window->ti) {
    for (size_t i = 0; i < observer.count; ++i) {
      struct code_range range = observer.ranges[i];
      if (pc >= range.begin && pc < range.end) {
        evidence->begin = range.begin;
        evidence->end = range.end;
        error = 0;
        break;
      }
    }
    observer.ti = NULL;
    free(observer.ranges);
    observer.ranges = NULL;
    observer.count = observer.capacity = 0;
    observer.sealed = observer.error = 0;
  }
  pthread_mutex_unlock(&lock);

  if (window->ti && (*window->ti)->DisposeEnvironment(window->ti)) {
    error = EIO;
  }
  JNIEnv *env = window->env;
  (*env)->DeleteLocalRef(env, window->control);
  (*env)->DeleteLocalRef(env, window->type);
  return error;
}
