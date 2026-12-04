#define _GNU_SOURCE
#include "guest.h"
#include "signals/host-carrier-fault.h"
#include "host-wait-probe.h"
#include "host-worker.h"
#include "signals/java-signal-window.h"
#include "vm.h"
#include <android/log.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
  SIGNAL_ON_JAVA = 2,
  SIGNAL_ON_INTERPRETER,
  SIGNAL_ON_WAIT,
  SIGNAL_COMPAT,
  SIGNAL_RECOVERY
};

struct trial {
  const char *mode;
  JavaVM *art, *hotspot;
  jclass payload;
  pid_t carrier, cleanup;
  uint64_t worker_module;
  struct worker_sample *worker;
  int worker_mode, pinned, pthread_exit_path, async_signal, carrier_signal;
  int carrier_fault, codec;
  char result[512], failure[240];
};

/* Only the caller writes before pthread_create or after pthread_join. */
static int fail(struct trial *t, const char *stage, int code) {
  if (!*t->failure) {
    snprintf(t->failure, sizeof t->failure, "%s (%d)", stage, code);
    __android_log_print(ANDROID_LOG_ERROR, "GWEmbedded", "%s", t->failure);
  }
  return -1;
}

static int java_error(struct trial *t, JNIEnv *env, const char *stage) {
  if (!(*env)->ExceptionCheck(env)) {
    return 0;
  }

  jthrowable error = (*env)->ExceptionOccurred(env);
  (*env)->ExceptionDescribe(env);
  (*env)->ExceptionClear(env);

  jclass cls = (*env)->GetObjectClass(env, error);
  jmethodID to_string =
      cls ? (*env)->GetMethodID(env, cls, "toString", "()Ljava/lang/String;")
          : NULL;
  if (to_string) {
    jstring name = (*env)->CallObjectMethod(env, error, to_string);
    if (!(*env)->ExceptionCheck(env) && name) {
      const char *message = (*env)->GetStringUTFChars(env, name, NULL);
      if (message) {
        __android_log_print(ANDROID_LOG_ERROR, "GWEmbedded", "%s: %s", stage,
                            message);
        (*env)->ReleaseStringUTFChars(env, name, message);
      }
      (*env)->DeleteLocalRef(env, name);
    }
  }
  (*env)->ExceptionClear(env);
  if (cls) {
    (*env)->DeleteLocalRef(env, cls);
  }
  (*env)->DeleteLocalRef(env, error);
  return fail(t, stage, EPROTO);
}

static int prepare_guest(const struct trial *t) {
  const char *lib = getenv("GW_EMBEDDED_LIBDIR");
  if (!lib) {
    return EINVAL;
  }
  const char *names[] = {"libtrial_loader.so", "libtrial_service.so",
                         t->worker_mode             ? "libtrial_worker.so"
                         : !strcmp(t->mode, "zstd") ? "libtrial_zstd.so"
                         : !strcmp(t->mode, "lz4")  ? "libtrial_lz4.so"
                                                    : "libtrial_snappy.so",
                         "libtrial_ie.so", "libtrial_recovery.so"};
  char paths[sizeof names / sizeof *names][PATH_MAX];
  for (size_t i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
    if (snprintf(paths[i], sizeof paths[i], "%s/%s", lib, names[i]) >=
        PATH_MAX) {
      return ENAMETOOLONG;
    }
  }
  return guest_prepare(paths[0], getenv("GW_GUEST_ALIASES"), paths[1], paths[2],
                       paths[3], paths[4]);
}

static int run_workload(struct trial *t, JNIEnv *env) {
  if (!t->payload) {
    jclass cls = (*env)->FindClass(env, "probe/snappy/Payload");
    if (java_error(t, env, "find Payload") || !cls) {
      return fail(t, "find Payload", ENOENT);
    }
    t->payload = (*env)->NewGlobalRef(env, cls);
    if (!t->payload) {
      return fail(t, "retain system payload", ENOMEM);
    }

    int rc = guest_watch_load(env, t->payload, t->mode);
    if (rc) {
      return fail(t, "prepare Java load stack observation", rc);
    }
  }
  jclass cls = t->payload;
  jmethodID run =
      (*env)->GetStaticMethodID(env, cls, "run",
                                "(Ljava/lang/String;Ljava/lang/String;Ljava/"
                                "lang/String;)Ljava/lang/String;");
  if (java_error(t, env, "resolve Payload.run") || !run) {
    return fail(t, "resolve Payload.run", ENOENT);
  }

  const char *values[] = {t->mode, getenv("GW_SNAPPY_IMAGE"),
                          getenv("GW_SNAPPY_JAR")};
  jvalue args[3];
  for (size_t i = 0; i < 3; ++i) {
    if (!values[i] || !(args[i].l = (*env)->NewStringUTF(env, values[i]))) {
      return fail(t, "prepare Payload.run arguments", EINVAL);
    }
  }
  jstring result = (*env)->CallStaticObjectMethodA(env, cls, run, args);
  if (java_error(t, env, "Payload.run") || !result) {
    return fail(t, "missing workload result", EPROTO);
  }
  const char *value = (*env)->GetStringUTFChars(env, result, NULL);
  if (!value) {
    return fail(t, "read workload result", ENOMEM);
  }
  int n = snprintf(t->result, sizeof t->result, "%s", value);
  (*env)->ReleaseStringUTFChars(env, result, value);
  return (n < 0 || (size_t)n >= sizeof t->result)
             ? fail(t, "result length", EOVERFLOW)
             : 0;
}

static int run_carrier_probe(struct trial *t, JNIEnv *env) {
  jclass thread = (*env)->FindClass(env, "java/lang/Thread");
  jmethodID current =
      thread ? (*env)->GetStaticMethodID(env, thread, "currentThread",
                                         "()Ljava/lang/Thread;")
             : NULL;
  jobject expected =
      current ? (*env)->CallStaticObjectMethod(env, thread, current) : NULL;
  if (java_error(t, env, "capture Java carrier") || !expected) {
    return fail(t, "capture Java carrier", EPROTO);
  }

  uintptr_t pc = 0;
  int injected = 0;
  int waiting = t->carrier_signal == SIGNAL_ON_WAIT;
  int compatibility = t->carrier_signal == SIGNAL_COMPAT;
  int recovery = t->carrier_signal == SIGNAL_RECOVERY;
  int java = t->carrier_signal == SIGNAL_ON_JAVA ||
             t->carrier_signal == SIGNAL_ON_INTERPRETER;
  struct host_wait_report waits = {0};
  struct java_signal_evidence evidence = {.interpreted = t->carrier_signal ==
                                                         SIGNAL_ON_INTERPRETER};
  int rc;
  if (recovery) {
    rc = guest_carrier_recovery(env);
  } else if (compatibility) {
    rc = guest_carrier_compatibility(env);
  } else if (waiting) {
    rc = guest_carrier_wait(env, &waits);
  } else if (t->carrier_fault) {
    rc = guest_carrier_fault(env, t->carrier_fault, &pc, &injected);
  } else {
    rc = guest_carrier_signal(env, &pc, java ? &evidence : NULL);
  }
  if (rc) {
    java_error(t, env, "carrier fault JVM check");
    return fail(t, "deliver Guest signal or fault on bionic carrier", rc);
  }

  jmethodID method = (*env)->GetStaticMethodID(
      env, t->payload,
      java || waiting || compatibility || recovery ? "javaSignalReply"
                                                   : "carrierSignalReply",
      "(Ljava/lang/Thread;I)I");
  if (java_error(t, env, "resolve post-signal Java callback") || !method) {
    return fail(t, "resolve post-signal Java callback", EPROTO);
  }
  jint reply =
      (*env)->CallStaticIntMethod(env, t->payload, method, expected, 41);
  if (java_error(t, env, "post-signal Java callback") || reply != 83) {
    return fail(t, "post-signal Java callback", EPROTO);
  }

  if (t->carrier_fault) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "CARRIER_FAULT pid=%d tid=%d signum=%d pc=%lx source=%s "
        "guest=1 host=1 external=1 restored=1 reply=%d",
        getpid(), gettid(), t->carrier_fault, (unsigned long)pc,
        injected ? "self-queued-control" : "native-fault", reply);
  } else if (recovery) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "CARRIER_RECOVERY pid=%d tid=%d native=2 managed=24 cancelled=2 "
        "normal=13 parked=2 suspended=2 overlap_rejected=2 variants=12 "
        "finally_pairs=45 "
        "jni_release=28 monitors=47 process_batches=2 "
        "guest_jni=1 reply=%d",
        getpid(), gettid(), reply);
  } else if (compatibility) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "CARRIER_COMPAT pid=%d tid=%d directed=3 queued=1 native_jumps=2 "
        "host_context_rejected=1 read_restart=2 raw_ppoll_eintr=1 "
        "process=4 process_rt=3 process_host=1 guest_jni=1 "
        "reply=%d",
        getpid(), gettid(), reply);
  } else if (waiting) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "CARRIER_WAIT pid=%d tid=%d cases=%u guest=%u host=%u readiness=%u "
        "guest_jni=1 reply=%d",
        getpid(), gettid(), waits.cases, waits.hidden, waits.visible,
        waits.readiness, reply);
  } else if (java) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "CARRIER_JAVA pid=%d tid=%d mode=%s pc=%lx code=%lx-%lx "
        "checksum=%016llx "
        "tp=1 platform=1 errno=1 mask=1 altstack=1 host_winch=2 guest_jni=1 "
        "reply=%d",
        getpid(), gettid(), evidence.interpreted ? "interpreted" : "compiled",
        (unsigned long)pc, (unsigned long)evidence.begin,
        (unsigned long)evidence.end, (unsigned long long)evidence.checksum,
        reply);
  } else {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "CARRIER_SIGNAL pid=%d tid=%d pc=%lx "
        "tp=1 platform=1 errno=1 mask=1 altstack=1 host_winch=2 reply=%d",
        getpid(), gettid(), (unsigned long)pc, reply);
  }
  return 0;
}

static int await_close(struct trial *, JNIEnv *);

static void run_codec_reload(struct trial *t, JNIEnv *env) {
  for (unsigned round = 1; round <= 2; ++round) {
    if ((*env)->PushLocalFrame(env, 12) != JNI_OK) {
      fail(t, "create codec JNI frame", ENOMEM);
      return;
    }
    int result = run_workload(t, env);
    int retired = result ? 0 : guest_finish_carrier(env);
    (*env)->PopLocalFrame(env, NULL);
    if (result || retired || await_close(t, env)) {
      fail(t, "retire codec carrier", retired);
      return;
    }

    int error = guest_codec_cycle(round, round < 2);
    if (error) {
      fail(t, "verify codec unload and lease", error);
      return;
    }
  }

  int error = embedded_vm_restore(env, guest_unload_key());
  if (error || (error = guest_stop())) {
    fail(t, "restore codec loader", error);
  }
}

static void *carrier_main(void *opaque) {
  struct trial *t = opaque;
  JNIEnv *env = NULL;
  t->carrier = gettid();
  int rc;
  if (t->carrier_fault && (rc = host_carrier_fault_install(t->carrier_fault))) {
    fail(t, "publish predecessor before HotSpot startup", rc);
    return NULL;
  }
  rc = embedded_vm_start(t->art, &t->hotspot, &env,
                         t->carrier_signal == SIGNAL_ON_INTERPRETER);
  if (rc) {
    fail(t, "start embedded HotSpot", rc);
    if (t->carrier_fault) {
      host_carrier_fault_release(t->carrier_fault);
    }
    return NULL;
  }

  if ((rc = prepare_guest(t))) {
    fail(t, "prepare Guest loader", rc);
  } else if (t->worker_mode) {
    rc = guest_worker_start(env, t->pinned, t->pthread_exit_path,
                            t->async_signal, &t->worker, &t->worker_module);
    if (rc) {
      fail(t, "start GNU worker", rc);
    }
  } else if ((rc = embedded_vm_install(env))) {
    java_error(t, env, "install JRE adapter");
    fail(t, "install JRE adapter", rc);
  } else if (t->codec) {
    run_codec_reload(t, env);
    if (t->payload) {
      (*env)->DeleteGlobalRef(env, t->payload);
    }
  } else if ((*env)->PushLocalFrame(env, 12) != JNI_OK) {
    fail(t, "create JNI local frame", ENOMEM);
  } else {
    int probing = t->carrier_signal || t->carrier_fault;
    if (!run_workload(t, env) && (!probing || !run_carrier_probe(t, env)) &&
        (rc = guest_finish_carrier(env))) {
      fail(t, "finish Guest carrier", rc);
    }
    java_error(t, env, "workload JNI cleanup");
    (*env)->PopLocalFrame(env, NULL);
  }
  if ((rc = (*t->hotspot)->DetachCurrentThread(t->hotspot)) != JNI_OK) {
    fail(t, "detach workload carrier", rc);
  }
  if (t->carrier_fault && (rc = host_carrier_fault_release(t->carrier_fault))) {
    fail(t, "retire carrier signal registration", rc);
  }
  return NULL;
}

static int await_close(struct trial *t, JNIEnv *env) {
  jmethodID wait =
      (*env)->GetStaticMethodID(env, t->payload, "awaitUnload", "()Z");
  if (java_error(t, env, "resolve awaitUnload") || !wait) {
    return fail(t, "resolve awaitUnload", ENOENT);
  }
  jboolean collected = (*env)->CallStaticBooleanMethod(env, t->payload, wait);
  if (java_error(t, env, "awaitUnload") || !collected) {
    return fail(t, "collect workload ClassLoader", ETIMEDOUT);
  }

  /* Native unload can follow weak-reference clearing on either VM layout. */
  for (int attempt = 0; attempt < 500 && !guest_is_closed(); ++attempt) {
    usleep(20000);
  }
  if (!guest_is_closed()) {
    return fail(t, "HotSpot native library unload", ETIMEDOUT);
  }
  return 0;
}

static void *cleanup_main(void *opaque) {
  struct trial *t = opaque;
  JNIEnv *env = NULL;
  t->cleanup = gettid();
  jint rc = (*t->hotspot)->AttachCurrentThread(t->hotspot, &env, NULL);
  if (rc != JNI_OK) {
    fail(t, "attach cleanup carrier", rc);
    return NULL;
  }

  if (!await_close(t, env)) {
    if ((rc = embedded_vm_restore(env, guest_unload_key()))) {
      fail(t, "restore JRE adapter", rc);
    } else if ((rc = guest_stop())) {
      fail(t, "stop Guest loader", rc);
    }
  }
  (*env)->DeleteGlobalRef(env, t->payload);
  if ((rc = (*t->hotspot)->DetachCurrentThread(t->hotspot)) != JNI_OK) {
    fail(t, "detach cleanup carrier", rc);
  }
  return NULL;
}

static int on_thread(struct trial *t, void *(*fn)(void *)) {
  pthread_t thread;
  int rc = pthread_create(&thread, NULL, fn, t);
  if (rc) {
    return fail(t, "create bionic thread", rc);
  }
  /* A successful create with default attributes returns a joinable thread. */
  if (pthread_join(thread, NULL)) {
    abort();
  }
  return *t->failure ? -1 : 0;
}

static int format_calls(const struct guest_evidence *e, int bundled, char *out,
                        size_t capacity) {
  size_t used = 0;
  int count = bundled ? SNAPPY_METHOD_COUNT : 3;
  for (int i = 0; i < count; ++i) {
    int n = snprintf(out + used, capacity - used, "%s%d", i ? "/" : "",
                     e->calls[i]);
    if (n < 0 || (size_t)n >= capacity - used) {
      return EOVERFLOW;
    }
    used += (size_t)n;
  }
  return 0;
}

JNIEXPORT jstring JNICALL Java_dev_glibcworker_embeddedload_Runner_exercise(
    JNIEnv *env, jclass type, jstring mode, jint carrier_signal,
    jint carrier_fault) {
  (void)type;
  if (!mode) {
    return NULL;
  }
  struct trial t = {0};
  t.mode = (*env)->GetStringUTFChars(env, mode, NULL);
  if (!t.mode) {
    return NULL;
  }
  t.worker_mode = !strncmp(t.mode, "worker-", 7);
  t.codec = !strcmp(t.mode, "zstd") || !strcmp(t.mode, "lz4");
  t.pinned = t.worker_mode && strcmp(t.mode, "worker-unpinned");
  t.pthread_exit_path = !strcmp(t.mode, "worker-pthread-exit");
  t.async_signal = !strcmp(t.mode, "worker-async");
  t.carrier_signal = carrier_signal;
  t.carrier_fault = carrier_fault;
  if ((*env)->GetJavaVM(env, &t.art) != JNI_OK) {
    fail(&t, "read ART VM handle", ENODEV);
  } else if (!on_thread(&t, carrier_main)) {
    if (t.worker_mode) {
      int rc = worker_lifecycle(t.hotspot, t.worker_module, t.worker, t.pinned,
                                t.result, sizeof t.result, &t.cleanup);
      if (rc) {
        fail(&t, "GNU worker callback or close order", rc);
      }
    } else if (!t.codec) {
      on_thread(&t, cleanup_main);
    }
  }
  int bundled = !strcmp(t.mode, "bundled");
  (*env)->ReleaseStringUTFChars(env, mode, t.mode);

  struct guest_evidence e;
  guest_evidence(&e);
  char calls[SNAPPY_METHOD_COUNT * 12] = {0};
  if (format_calls(&e, bundled, calls, sizeof calls)) {
    fail(&t, "format native call counters", EOVERFLOW);
  }
  char result[1024];
  int n = snprintf(
      result, sizeof result,
      "%s carrier_tid=%d cleanup_tid=%d distinct_vms=%d loads=%d finds=%d "
      "calls=%s exceptions=%d tls_checks=%d finished=%d unloads=%d "
      "active=%d peak=%d resident=%d stale=%d errors=%d "
      "owner_calls=%d owner_tid=%d owner_x18=%d ie=%d le=%d dynamic_tls=%d",
      t.result, t.carrier, t.cleanup, t.hotspot && t.hotspot != t.art, e.loads,
      e.finds, calls, e.exceptions, e.tls_checks, e.finished, e.unloads,
      e.active, e.peak, e.resident, e.stale, e.errors, e.owner_calls,
      e.owner_tid, e.owner_x18, e.ie_verified, e.le_verified,
      e.dynamic_tls_verified);
  if (n < 0 || (size_t)n >= sizeof result) {
    fail(&t, "format result", EOVERFLOW);
  }
  __android_log_print(ANDROID_LOG_INFO, "GWEmbedded", "pid=%d %s", getpid(),
                      result);
  if (*t.failure) {
    jclass error = (*env)->FindClass(env, "java/lang/IllegalStateException");
    if (error) {
      (*env)->ThrowNew(env, error, t.failure);
    }
    return NULL;
  }
  return (*env)->NewStringUTF(env, result);
}
