#define _GNU_SOURCE
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#ifdef GW_TEST_BOUNDARY_BINDINGS
#include <malloc.h>
#endif
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "dlopen_backend.h"
#include "loader_backend.h"
#include "runtime_bridge.h"
#include "rpc_metrics.h"
#include "jni_vm_adapter.h"
#include "vm-start.h"
#ifdef GW_TEST_SNAPPY_SIGNAL
#include "snappy-signal.h"
#endif
#ifdef GW_POINTER_AUDIT
#include "pointer_audit.h"
#endif
#ifdef GW_TEST_BOUNDARY_COST
#include <inttypes.h>
#include <sys/resource.h>
#endif

struct trial {
  JavaVM *art;
  jboolean interpreted, destroy_vm;
  const char *native, *aliases, *files;
  const char *failed;
  int error;
};

static int report = -1;

static void *bridge_dso;
static jint (*stop_guest)(JNIEnv *);
static int checked_busy;
static jint (JNICALL *loader_state)(void);
static int verify_loader_owner(void) {
  const char *symbols[] = {"JVM_BambooGuestLoaderStateV1", "JVM_BambooLoadGuestV1",
                           "JVM_BambooFindGuestV1", "JVM_BambooUnloadGuestV1"};
  void *base = NULL;
  for (size_t i = 0; i < sizeof symbols / sizeof symbols[0]; i++) {
    Dl_info info;
    void *entry = dlsym(RTLD_DEFAULT, symbols[i]);
    if (!entry || !dladdr(entry, &info) || !info.dli_fname) return ENOSYS;
    const char *name = strrchr(info.dli_fname, '/');
    if (strcmp(name ? name + 1 : info.dli_fname, "libjvm.so") ||
        (base && info.dli_fbase != base)) return EPROTO;
    if (i == 0) loader_state = entry;
    base = info.dli_fbase;
  }
  return loader_state() == 0 ? 0 : EPROTO;
}
static int (*detach_guest)(JNIEnv *);

static int64_t nanos(clockid_t clock) {
  struct timespec now;
  clock_gettime(clock, &now);
  return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

/* Only the functional probe wraps the VM carrier callbacks. */
typedef const struct gw_jni_guest_stubs_v1 *StubTable;
static jint (*exchange_stubs)(StubTable, StubTable);
static jlong (*wrapper_count)(void);
static StubTable stubs, selected;
static jlong initial_wrappers;
static jlong (*inline_count)(void);
static jlong initial_inline;
#ifndef GW_TEST_BOUNDARY_COST
#define GW_TEST_INLINE_CALLS
#include "inline-check.h"
#endif

static int prepare_wrappers(const struct trial *t) {
  (void)t;
  stubs = (StubTable)gw_jni_get_guest_stubs_v5();
  if (!stubs || stubs->version != GW_JNI_GUEST_STUBS_V5) return ENOTSUP;
  inline_count = dlsym(RTLD_DEFAULT, "JVM_BambooGuestInlineCountV1");
  if (!inline_count) return ENOSYS;
  initial_inline = inline_count();
  exchange_stubs = dlsym(RTLD_DEFAULT, "JVM_BambooExchangeGuestStubsV1");
  wrapper_count = dlsym(RTLD_DEFAULT, "JVM_BambooGuestWrapperCountV1");
  if (!stubs || !exchange_stubs || !wrapper_count) return ENOSYS;
  struct gw_jni_guest_stubs_v1 other = *stubs;
  if (exchange_stubs(NULL, stubs) != JNI_ERR ||
      exchange_stubs(&other, NULL) != JNI_ERR) return EPROTO;
  selected = stubs;
#ifdef GW_TEST_INLINE_CALLS
  sdk_inline = (const struct gw_jni_guest_stubs_v3 *)selected;
  if (selected->size != sizeof *sdk_inline || !sdk_inline->enter ||
      !sdk_inline->leave) return EPROTO;
  probe_inline = *sdk_inline;
  probe_inline.enter = probe_enter;
  probe_inline.leave = probe_leave;
  selected = &probe_inline.base;
#endif
  if (exchange_stubs(stubs, NULL) != JNI_OK ||
      exchange_stubs(NULL, selected) != JNI_OK) return EPROTO;
  printf("BAMBOO_GUEST_DISPATCH version=%u\n", selected->version);
  initial_wrappers = wrapper_count();
  return 0;
}

static int check_wrappers(const struct trial *t) {
  int compiled = !t->interpreted;
  jlong generated = wrapper_count() - initial_wrappers;
  printf("BAMBOO_GUEST_WRAPPERS enabled=%d generated=%lld\n",
         compiled, (long long)generated);
  jlong inlined = inline_count() - initial_inline;
  printf("BAMBOO_INLINE_WRAPPERS enabled=%d generated=%lld\n",
         compiled, (long long)inlined);
  if (compiled ? (inlined <= 0 || inlined > generated) : inlined != 0)
    return EPROTO;
#ifdef GW_TEST_INLINE_CALLS
  if (check_inline_calls()) return EPROTO;
#endif
  if (selected != stubs &&
      (exchange_stubs(selected, NULL) != JNI_OK ||
       exchange_stubs(NULL, stubs) != JNI_OK)) return EPROTO;
  return (compiled ? generated > 0 : generated == 0) ? 0 : EPROTO;
}

#ifdef GW_TEST_JVMTI
#include <jvmti.h>
#include <stdatomic.h>
static jvmtiEnv *tool;
static jniNativeInterface *saved_jni;
static jlong (JNICALL *original_read)(JNIEnv *, jobject, jfieldID);
static jlong (JNICALL *original_a)(JNIEnv *, jclass, jmethodID, const jvalue *);
static jlong (JNICALL *original_v)(JNIEnv *, jclass, jmethodID, va_list);
static jint *(JNICALL *original_get_ints)(JNIEnv *, jintArray, jboolean *);
static void (JNICALL *original_release_ints)(JNIEnv *, jintArray, jint *, jint);
static jint(JNICALL *original_enter)(JNIEnv *, jobject);
static jint(JNICALL *original_exit)(JNIEnv *, jobject);
static _Thread_local jobject watched_receiver;
static _Thread_local unsigned other_reads;
static _Thread_local unsigned field_calls, a_calls, v_calls, array_gets,
    array_releases;
static _Thread_local unsigned monitor_enters, monitor_exits;

static jint JNICALL watched_enter(JNIEnv *env, jobject obj) {
  monitor_enters++;
  return original_enter(env, obj);
}

static jint JNICALL watched_exit(JNIEnv *env, jobject obj) {
  monitor_exits++;
  return original_exit(env, obj);
}

static jint *JNICALL watched_get_ints(JNIEnv *env, jintArray array, jboolean *copy) {
  array_gets++;
  return original_get_ints(env, array, copy);
}

static void JNICALL watched_release_ints(JNIEnv *env, jintArray array, jint *p, jint mode) {
  array_releases++;
  original_release_ints(env, array, p, mode);
}

static jlong JNICALL watched_read(JNIEnv *env, jobject obj, jfieldID field) {
  // Reflection on older VMs can read unrelated long fields on this thread.
  if (watched_receiver && (*env)->IsSameObject(env, obj, watched_receiver)) {
    field_calls++;
  } else {
    other_reads++;
  }
  return original_read(env, obj, field);
}

static jlong JNICALL watched_a(JNIEnv *env, jclass cls, jmethodID method, const jvalue *args) {
  a_calls++;
  return original_a(env, cls, method, args);
}

static jlong JNICALL watched_v(JNIEnv *env, jclass cls, jmethodID method, va_list args) {
  v_calls++;
  return original_v(env, cls, method, args);
}
#endif

static jint JNICALL watch_dispatch(JNIEnv *env, jclass cls, jobject receiver) {
  (void)cls;
#ifdef GW_TEST_JVMTI
  if (!receiver) {
    if (!saved_jni || (*tool)->SetJNIFunctionTable(tool, saved_jni)) return -2;
    (*tool)->Deallocate(tool, (unsigned char *)saved_jni);
    saved_jni = NULL;
    (*env)->DeleteGlobalRef(env, watched_receiver);
    watched_receiver = NULL;
    printf(
        "BOUNDARY_JVMTI calls=%u restored=1 static_a=%u static_v=%u get=%u "
        "release=%u "
        "enter=%u exit=%u other_reads=%u\n",
        field_calls, a_calls, v_calls, array_gets, array_releases,
        monitor_enters, monitor_exits, other_reads);
    if (monitor_enters != 1 || monitor_exits != 1) {
      return -2;
    }
    if (field_calls != 1 || a_calls + v_calls != 2 || array_gets != 1 || array_releases != 1) return -2;
    return (jint)v_calls;
  }
  JavaVM *vm = NULL;
  if (!tool && ((*env)->GetJavaVM(env, &vm) != JNI_OK ||
                (*vm)->GetEnv(vm, (void **)&tool, JVMTI_VERSION_1_2) != JNI_OK)) return -2;
  if (saved_jni || (*tool)->GetJNIFunctionTable(tool, &saved_jni)) return -2;
  watched_receiver = (*env)->NewGlobalRef(env, receiver);
  if (!watched_receiver) {
    (*tool)->Deallocate(tool, (unsigned char *)saved_jni);
    saved_jni = NULL;
    return -2;
  }
  other_reads = 0;
  /* Use the full VM-sized allocation. The NDK declares only its JNI 1.6
   * prefix and its C struct tag differs from the JDK's tag. */
  struct JNINativeInterface *slots = (void *)saved_jni;
  original_read = slots->GetLongField;
  original_a = slots->CallStaticLongMethodA;
  original_v = slots->CallStaticLongMethodV;
  original_get_ints = slots->GetIntArrayElements;
  original_release_ints = slots->ReleaseIntArrayElements;
  original_enter = slots->MonitorEnter;
  original_exit = slots->MonitorExit;
  monitor_enters = monitor_exits = 0;
  field_calls = a_calls = v_calls = array_gets = array_releases = 0;
  slots->MonitorEnter = watched_enter;
  slots->MonitorExit = watched_exit;
  slots->GetIntArrayElements = watched_get_ints;
  slots->ReleaseIntArrayElements = watched_release_ints;
  slots->GetLongField = watched_read;
  slots->CallStaticLongMethodA = watched_a;
  slots->CallStaticLongMethodV = watched_v;
  jvmtiError rc = (*tool)->SetJNIFunctionTable(tool, saved_jni);
  slots->MonitorEnter = original_enter;
  slots->MonitorExit = original_exit;
  slots->GetIntArrayElements = original_get_ints;
  slots->ReleaseIntArrayElements = original_release_ints;
  slots->GetLongField = original_read;
  slots->CallStaticLongMethodA = original_a;
  slots->CallStaticLongMethodV = original_v;
  if (rc) {
    (*env)->DeleteGlobalRef(env, watched_receiver);
    watched_receiver = NULL;
    (*tool)->Deallocate(tool, (unsigned char *)saved_jni);
    saved_jni = NULL;
  }
  return rc ? -2 : 0;
#else
  (void)env;
  (void)receiver;
  return -1;
#endif
}

static jint JNICALL guest_capabilities(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  jint result = 0;
  if (dlsym(bridge_dso, "gw_jni_set_carrier_router_v1")) result |= 1;
  result |= 2;
  return result;
}

static jboolean JNICALL matches_host_env(JNIEnv *env, jclass cls, jlong candidate) {
  (void)cls;
  return (uintptr_t)env == (uintptr_t)candidate;
}

#ifdef GW_TEST_BOUNDARY_BINDINGS
static jlong JNICALL bionic_allocated(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return (jlong)mallinfo().uordblks;
}
#endif

#ifdef GW_TEST_BOUNDARY_COST
static void JNICALL boundary_usage(JNIEnv *env, jclass cls, jlongArray result) {
  (void)cls;
  struct timespec cpu;
  struct rusage usage;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) ||
      getrusage(RUSAGE_THREAD, &usage)) {
    jclass failure = (*env)->FindClass(env, "java/lang/IllegalStateException");
    if (failure) {
      (*env)->ThrowNew(env, failure, "Native thread counters unavailable");
    }
    return;
  }

  jlong values[] = {(jlong)cpu.tv_sec * 1000000000 + cpu.tv_nsec,
                    usage.ru_nvcsw, usage.ru_nivcsw};
  (*env)->SetLongArrayRegion(env, result, 0, 3, values);
}

static jboolean JNICALL boundary_metrics(JNIEnv *env, jclass cls, jstring side,
                                         jstring operation, jboolean begin) {
  (void)cls;
  int (*snapshot)(struct gw_rpc_breakdown *, size_t) =
      dlsym(RTLD_DEFAULT, "gw_rpc_breakdown_snapshot");
  if (!snapshot) {
    return JNI_FALSE;
  }

  static struct gw_rpc_breakdown before, after;
  if (begin) {
    return snapshot(&before, sizeof before) == 0;
  }
  if (snapshot(&after, sizeof after)) {
    return JNI_FALSE;
  }

  const char *label = (*env)->GetStringUTFChars(env, side, NULL);
  if (!label) {
    return JNI_FALSE;
  }
  const char *name = (*env)->GetStringUTFChars(env, operation, NULL);
  if (name) {
    for (unsigned domain = 0; domain < 2; domain++) {
      const struct gw_rpc_stage_cost *a = domain ? before.guest : before.host;
      const struct gw_rpc_stage_cost *b = domain ? after.guest : after.host;
      for (unsigned i = 0; i < GW_RPC_STAGE_COUNT; i++) {
        if (b[i].calls > a[i].calls) {
          printf("BOUNDARY_STAGE,%s,%s,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64
                 ",%" PRIu64 "\n",
                 label, name, domain, i, b[i].calls - a[i].calls,
                 b[i].samples - a[i].samples, b[i].wall_ns - a[i].wall_ns,
                 b[i].cpu_ns - a[i].cpu_ns);
        }
      }
    }
    for (unsigned i = 0; i < GW_RPC_API_SLOTS; i++) {
      if (after.api[i].existing_hits > before.api[i].existing_hits) {
        printf("BOUNDARY_API,%s,%s,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64
               ",%" PRIu64 "\n",
               label, name, i,
               after.api[i].existing_hits - before.api[i].existing_hits,
               after.api[i].executed_calls - before.api[i].executed_calls,
               after.api[i].samples - before.api[i].samples,
               after.api[i].cpu_ns - before.api[i].cpu_ns);
      }
    }
    fflush(stdout);
    (*env)->ReleaseStringUTFChars(env, operation, name);
  }
  (*env)->ReleaseStringUTFChars(env, side, label);
  return name != NULL;
}
#endif

static jlong JNICALL host_tp(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return (jlong)(uintptr_t)__builtin_thread_pointer();
}

static jint JNICALL host_tid(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return gettid();
}

static jint JNICALL report_descriptor(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  /* Called inside JNI_OnLoad. The module is still provisional. A refused
     stop must leave both the loader and the compiled wrapper route live. */
  if (!checked_busy) {
    if (detach_guest(env) != EBUSY) return -1;
    if (stop_guest(env) != EBUSY) return -1;
    if (loader_state() != 2) return -1;
    checked_busy = 1;
  }
  return report;
}

static jint JNICALL unloads(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  struct stat info;
  if (fstat(report, &info)) {
    return -1;
  }
  if (info.st_size) {
    char result;
    if (pread(report, &result, 1, info.st_size - 1) != 1 || result != 'u') {
      return -1;
    }
  }
  return (jint)info.st_size;
}

static jboolean JNICALL mapped(JNIEnv *env, jclass cls, jstring name) {
  (void)cls;
  FILE *maps = fopen("/proc/self/maps", "re");
  if (!maps) {
    return JNI_TRUE;
  }
  const char *image = (*env)->GetStringUTFChars(env, name, NULL);
  if (!image) {
    fclose(maps);
    return JNI_TRUE;
  }
  char line[4096];
  jboolean found = JNI_FALSE;
  while (fgets(line, sizeof line, maps)) {
    if (strstr(line, image)) {
      found = JNI_TRUE;
      break;
    }
  }
  fclose(maps);
  (*env)->ReleaseStringUTFChars(env, name, image);
  return found;
}

static jint JNICALL retire(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return gw_host_runtime_release_thread();
}

struct attachment_test {
  JavaVM *vm;
  jclass methods;
  jmethodID probe;
  int completed;
};

static void *reattach_worker(void *arg) {
  struct attachment_test *test = arg;
  JavaVM *vm = test->vm;
  int tid = gettid();
  jlong tp = (jlong)(uintptr_t)__builtin_thread_pointer();
  for (int i = 0; i < 4; i++) {
    JNIEnv *env = NULL;
    if ((*vm)->AttachCurrentThreadAsDaemon(vm, &env, NULL) != JNI_OK) break;
    int ok = 1;
    for (int n = 1; n <= 2; n++) {
      jlong result = (*env)->CallStaticLongMethod(
          env, test->methods, test->probe, 10, (jlong)1000, 30.0, tp, tid);
      if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        ok = 0;
        break;
      }
      if (result != 1040 + n) {
        printf("BAMBOO_GUEST_DETACH cycle=%d expected=%d actual=%lld\n",
               i, 1040 + n, (long long)result);
        ok = 0;
        break;
      }
    }
    /* Deliberately omit release_thread. The same pthread survives detach. */
    if ((*vm)->DetachCurrentThread(vm) != JNI_OK || !ok ||
        (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_EDETACHED) {
      break;
    }
    test->completed++;
  }
  printf("BAMBOO_GUEST_DETACH tid=%d cycles=%d\n", tid, test->completed);
  return NULL;
}

static jint JNICALL check_reattach(JNIEnv *env, jclass cls, jclass methods) {
  (void)cls;
  struct attachment_test test = {0};
  if ((*env)->GetJavaVM(env, &test.vm) != JNI_OK) return EIO;
  test.probe = (*env)->GetStaticMethodID(env, methods, "export", "(IJDJI)J");
  if (!test.probe) return EPROTO;
  test.methods = (*env)->NewGlobalRef(env, methods);
  if (!test.methods) return ENOMEM;
  pthread_t thread;
  int error = pthread_create(&thread, NULL, reattach_worker, &test);
  if (!error) error = pthread_join(thread, NULL);
  (*env)->DeleteGlobalRef(env, test.methods);
  if (error) return error;
  return test.completed == 4 ? 0 : EPROTO;
}

static jlong JNICALL last_guest_handle(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return (jlong)gw_dlopen_last_handle();
}

static jboolean JNICALL lookup_loaded(JNIEnv *env, jclass cls, jlong handle) {
  (void)cls;
  const struct gw_dlopen_api_v1 *api =
      gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api);
  if (!api) {
    return JNI_FALSE;
  }

  void *entry;
  struct gw_loader_error error;
  int miss = api->find(env, (uint64_t)handle,
                       "Java_probe_borrowed_NativeMethods_hostOnly", "()I",
                       &entry, &error);
  if (miss != GW_NOT_FOUND || entry || (*env)->ExceptionCheck(env)) {
    return JNI_FALSE;
  }

  int hit = api->find(env, (uint64_t)handle,
                      "Java_probe_borrowed_NativeMethods_export", "(IJDJI)J",
                      &entry, &error);
  return hit == GW_OK && entry && !(*env)->ExceptionCheck(env);
}

static jlong JNICALL buffer_address(JNIEnv *env, jclass cls, jobject buffer) {
  (void)cls;
  return (jlong)(uintptr_t)(*env)->GetDirectBufferAddress(env, buffer);
}

static jboolean JNICALL pointer_audit_enabled(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
#ifdef GW_POINTER_AUDIT
  return JNI_TRUE;
#else
  return JNI_FALSE;
#endif
}

static jboolean JNICALL retired_guest_handle(JNIEnv *env, jclass cls,
                                             jlong handle) {
  (void)env;
  (void)cls;
  const struct gw_loader_api_v1 *api =
      gw_loader_query(GW_LOADER_ABI_V1, sizeof *api);
  return api && api->owns_handle((uint64_t)handle) &&
         api->module_state((uint64_t)handle) == GW_MODULE_STALE;
}

static int run_payload(JNIEnv *env, const char *jar, const char *image) {
  static const JNINativeMethod methods[] = {
      {"hostTp", "()J", host_tp},
      {"hostTid", "()I", host_tid},
      {"matchesHostEnv", "(J)Z", matches_host_env},
      {"guestCapabilities", "()I", guest_capabilities},
      {"watchDispatch", "(Ljava/lang/Object;)I", watch_dispatch},
      {"reportDescriptor", "()I", report_descriptor},
      {"unloaded", "()I", unloads},
      {"mappedImage", "(Ljava/lang/String;)Z", mapped},
      {"retireCarrier", "()I", retire},
      {"checkReattach", "(Ljava/lang/Class;)I", check_reattach},
      {"lastGuestHandle", "()J", last_guest_handle},
      {"lookupLoaded", "(J)Z", lookup_loaded},
      {"retiredGuestHandle", "(J)Z", retired_guest_handle},
      {"bufferAddress", "(Ljava/nio/ByteBuffer;)J", buffer_address},
      {"pointerAuditEnabled", "()Z", pointer_audit_enabled},
#ifdef GW_TEST_BOUNDARY_COST
      {"boundaryUsage", "([J)V", boundary_usage},
#ifdef GW_TEST_BOUNDARY_BINDINGS
      {"bionicAllocated", "()J", bionic_allocated},
#endif
      {"boundaryMetrics", "(Ljava/lang/String;Ljava/lang/String;Z)Z",
       boundary_metrics},
#endif
#ifdef GW_POINTER_AUDIT
      {"pointerAuditAlloc", "(I)J", gw_audit_alloc},
      {"pointerAuditBuffer", "(J)Ljava/nio/ByteBuffer;", gw_audit_buffer},
      {"pointerAuditCheck", "(JLjava/nio/ByteBuffer;IIZ)V", gw_audit_check},
      {"pointerAuditFree", "(JLjava/nio/ByteBuffer;)V", gw_audit_free},
#endif
#ifdef GW_TEST_SNAPPY_SIGNAL
      {"snappySignal", "(Z)I", snappy_signal},
      {"snappyMatches", "(Ljava/nio/ByteBuffer;Ljava/nio/ByteBuffer;I)Z",
       snappy_matches},
#endif
  };
  jclass cls = (*env)->FindClass(env, "probe/borrowed/Payload");
  if (!cls ||
      (*env)->RegisterNatives(env, cls, methods,
                              sizeof methods / sizeof *methods) != JNI_OK) {
    return EPROTO;
  }
  jmethodID run =
      (*env)->GetStaticMethodID(env, cls,
#ifdef GW_TEST_ZSTD_JNI_AUDIT
                                "runZstdAudit",
#elif defined(GW_TEST_BOUNDARY_PARALLEL)
                                "runBoundaryParallel",
#elif defined(GW_TEST_BOUNDARY_SWITCH)
                                "runBoundarySwitch",
#elif defined(GW_TEST_BOUNDARY_STAGES)
                                "runBoundaryStages",
#elif defined(GW_TEST_BOUNDARY_BINDINGS)
                                "runBoundaryBindings",
#elif defined(GW_TEST_BOUNDARY_DATA)
                                "runBoundaryData",
#elif defined(GW_TEST_BOUNDARY_ELEMENTS)
                                "runBoundaryElements",
#elif defined(GW_TEST_BOUNDARY_SIGNATURES)
                                "runBoundarySignatures",
#elif defined(GW_TEST_BOUNDARY_ZSTD)
                                "runBoundaryZstd",
#elif defined(GW_TEST_BOUNDARY_HANDLES)
                                "runBoundaryHandles",
#elif defined(GW_TEST_BOUNDARY_COST)
                                "runBoundaryCost",
#else
                                "runOnStarter",
#endif
                                "(Ljava/lang/String;Ljava/lang/String;)V");
  if (!run) {
    return EPROTO;
  }
  jstring archive = (*env)->NewStringUTF(env, jar);
  jstring module = archive ? (*env)->NewStringUTF(env, image) : NULL;
  if (!module) {
    return ENOMEM;
  }
  (*env)->CallStaticVoidMethod(env, cls, run, archive, module);
  return (*env)->ExceptionCheck(env) ? EPROTO : 0;
}

static int prepare_vm_signals(JNIEnv *env, const char *readable_file) {
  jclass cls = (*env)->FindClass(env, "dev/glibc/worker/GuestLibraries");
  jmethodID prepare =
      cls ? (*env)->GetStaticMethodID(env, cls, "prepareSignalRegistrations",
                                      "(Ljava/lang/String;)V")
          : NULL;
  jstring file = prepare ? (*env)->NewStringUTF(env, readable_file) : NULL;
  if (!file) {
    return EPROTO;
  }

  (*env)->CallStaticVoidMethod(env, cls, prepare, file);
  (*env)->DeleteLocalRef(env, file);
  (*env)->DeleteLocalRef(env, cls);
  return (*env)->ExceptionCheck(env) ? EPROTO : 0;
}

static int runtime_start(const struct trial *t, JNIEnv *env,
                         struct gw_loader_error *error) {
  char libraries[8192], loader[4096], service[4096], catalog[4096];
  snprintf(libraries, sizeof libraries, "%s:%s", t->aliases, t->native);
  snprintf(loader, sizeof loader, "%s/libguest_loader.so", t->native);
  snprintf(service, sizeof service, "%s/libguest_service.so", t->native);
  snprintf(catalog, sizeof catalog, "%s/images.tsv", t->files);
  struct gw_host_bridge_config bridge = {
      .abi_version = GW_HOST_BRIDGE_CONFIG_V2,
      .struct_size = sizeof bridge,
      .flags = GW_HOST_VM_ENV | GW_HOST_VM_HANDLES,
      .native_directory = t->native,
      .image_catalog = catalog,
  };
  printf("BAMBOO_JNI_MODE handles=1\n");
  struct gw_host_runtime_config runtime = {
      .version = GW_HOST_RUNTIME_CONFIG_V3,
      .borrowed_options = GW_HOST_BORROWED_X18,
      .size = sizeof runtime,
      .backend = GW_EXECUTION_BORROWED_CARRIER,
      .loader_path = loader,
      .library_path = libraries,
      .service_path = service,
      .bridge = &bridge,
  };
  (void)error;
  bridge_dso = dlopen("libglibc_bridge.so", RTLD_NOW | RTLD_NOLOAD);
  jint (*start)(JNIEnv *, void *, const void *) =
      dlsym(RTLD_DEFAULT, "BambooJDK_StartGuestV1");
  stop_guest = dlsym(RTLD_DEFAULT, "BambooJDK_StopGuestV1");
  if (!bridge_dso || !start || !stop_guest ||
      !dlsym(bridge_dso, "gw_jni_set_carrier_router_v1") ||
      dlsym(bridge_dso, "gw_jni_register_vm_adapter") ||
      dlsym(bridge_dso, "gw_jvm_jni_register") ||
      dlsym(bridge_dso, "gw_jvm_jni_set_profile")) {
    return ENOSYS;
  }
  int owner_error = verify_loader_owner();
  if (owner_error) return owner_error;
  detach_guest = dlsym(bridge_dso, "gw_host_runtime_detach_v1");
  if (!detach_guest) return ENOSYS;
#ifndef GW_TEST_BOUNDARY_COST
  /* An error before the bridge claims initialization must allow retry. */
  struct gw_host_runtime_config invalid = runtime;
  invalid.size = 0;
  if (start(env, bridge_dso, &invalid) != EINVAL || (*env)->ExceptionCheck(env)) {
    return EPROTO;
  }
  if (loader_state() != 0) return EPROTO;
  /* No configuration can silently downgrade to tokens or a private env. */
  const uint32_t rejected[] = {0, GW_HOST_VM_ENV, GW_HOST_VM_HANDLES,
                               GW_HOST_VM_ENV | GW_HOST_VM_HANDLES | GW_HOST_VM_ADAPTER};
  for (size_t i = 0; i < sizeof rejected / sizeof rejected[0]; ++i) {
    struct gw_host_bridge_config old = bridge;
    old.flags = rejected[i];
    invalid = runtime;
    invalid.bridge = &old;
    if (start(env, bridge_dso, &invalid) != EINVAL || (*env)->ExceptionCheck(env) ||
        loader_state() != 0) return EPROTO;
  }
  printf("BAMBOO_GUEST_OWNER retry_after_einval=1 rejected_modes=4\n");
#endif
  int rc = start(env, bridge_dso, &runtime);
  if (rc) {
    return rc;
  }
  if (start(env, bridge_dso, &runtime) != EALREADY) {
    return EPROTO;
  }
  if (loader_state() != 2) return EPROTO;
  printf("BAMBOO_HOTSPOT_LOADER owner=libjvm.so direct=1\n");
  printf("BAMBOO_GUEST_RUNTIME abi=1 adapter=0 duplicate_rejected=1\n");
  return 0;
}

struct stop_request {
  JavaVM *vm;
  int result, tid;
};

static void *stop_attached(void *arg) {
  struct stop_request *req = arg;
  JavaVM *vm = req->vm;
  JNIEnv *env = NULL;
  req->tid = gettid();
  if ((*vm)->AttachCurrentThreadAsDaemon(vm, &env, NULL) != JNI_OK) {
    return NULL;
  }
  req->result = stop_guest(env);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionDescribe(env);
    req->result = EPROTO;
  }
  if ((*vm)->DetachCurrentThread(vm) != JNI_OK) {
    req->result = EIO;
  }
  return NULL;
}

static int stop_from_other_thread(JavaVM *vm) {
  struct stop_request req = {.vm = vm, .result = EIO};
  pthread_t thread;
  int error = pthread_create(&thread, NULL, stop_attached, &req);
  if (error) return error;
  error = pthread_join(thread, NULL);
  if (error) return error;
  printf("BAMBOO_GUEST_OWNER starter_tid=%d stopper_tid=%d result=%d\n",
         gettid(), req.tid, req.result);
  return req.tid == gettid() ? EPROTO : req.result;
}

static int verify_rpc_profile(void) {
  return dlsym(RTLD_DEFAULT, "gw_rpc_breakdown_snapshot") ? EPROTO : 0;
}

static int destroy_after_hooks(JavaVM *vm, JNIEnv **caller) {
  JNIEnv *env = *caller;
  jint (*arm)(JNIEnv *) = dlsym(RTLD_DEFAULT, "BambooJDK_ArmGuestExitV1");
  if (!arm) return ENOSYS;
  jclass payload = (*env)->FindClass(env, "probe/borrowed/Payload");
  if (!payload) return EPROTO;
  jmethodID watch = (*env)->GetStaticMethodID(env, payload, "watchVmExit", "()V");
  if (!watch) return EPROTO;
  (*env)->CallStaticVoidMethod(env, payload, watch);
  if ((*env)->ExceptionCheck(env)) return EPROTO;
  int rc = arm(env);
  if (rc) return rc;
  if (arm(env) != EALREADY || full_host_state() != GW_HOST_READY) return EPROTO;
  *caller = NULL; /* The old JNIEnv is invalid after VM teardown. */
  jint result = (*vm)->DestroyJavaVM(vm);
  int stopped = full_host_state() == GW_HOST_STOPPED;
  printf("BAMBOO_GUEST_EXIT destroy=%d stopped=%d\n", result, stopped);
  return result == JNI_OK && stopped ? 0 : EIO;
}

static void *run(void *opaque) {
  struct trial *t = opaque;
  char log_path[4096];
  snprintf(log_path, sizeof log_path, "%s/native.log", t->files);
  int log = open(log_path, O_WRONLY | O_CLOEXEC | O_CREAT | O_TRUNC, 0600);
  if (log >= 0) {
    dup2(log, STDOUT_FILENO);
    dup2(log, STDERR_FILENO);
    close(log);
  }

  JNIEnv *env = NULL;
  JavaVM *vm = NULL;
#if defined(GW_TEST_BOUNDARY_COST) && !defined(GW_TEST_BOUNDARY_HANDLES)
  const enum domain_vm_mode mode = VM_BENCHMARK_EMBEDDED;
#else
  const enum domain_vm_mode mode =
      t->interpreted ? VM_CHECK_JNI_INTERPRETED : VM_CHECK_JNI_EMBEDDED;
#endif
  if (t->interpreted) {
#if (defined(GW_TEST_INLINE_CALLS) || defined(GW_TEST_BOUNDARY_HANDLES))
    printf("BAMBOO_GUEST_INTERPRETER Xint=1 check_jni=1\n");
#else
    t->failed = "unsupported Guest interpreter probe";
    t->error = ENOTSUP;
    return NULL;
#endif
  }
  t->failed = "create HotSpot";
  if ((*t->art)->GetEnv(t->art, (void **)&env, JNI_VERSION_1_6) !=
          JNI_EDETACHED ||
      domain_vm_start_with_paths(&vm, &env, mode, t->native, t->files) ||
      vm == t->art || !env) {
    return NULL;
  }
  char unload_path[4096], jar[4096], image[4096];
  snprintf(unload_path, sizeof unload_path, "%s/unloads", t->files);
  snprintf(jar, sizeof jar, "%s/methods.jar", t->files);
  snprintf(image, sizeof image, "%s/libborrowed_probe.so", t->native);

  t->failed = "initialize HotSpot external signal registrations";
  t->error = prepare_vm_signals(env, jar);
  if (t->error) {
    (*env)->ExceptionDescribe(env);
    return NULL;
  }
#ifdef GW_TEST_SNAPPY_SIGNAL
  t->failed = "register Snappy test action behind ART";
  t->error = snappy_signal_prepare();
  if (t->error) {
    return NULL;
  }
#endif

  report = open(unload_path, O_RDWR | O_CLOEXEC | O_CREAT | O_TRUNC, 0600);
  if (report < 0) {
    t->failed = "open unload report";
    t->error = errno;
    return NULL;
  }

  struct gw_loader_error error = {0};
  t->failed = "start SDK runtime";
  int64_t process = nanos(CLOCK_PROCESS_CPUTIME_ID);
  int64_t wall = nanos(CLOCK_MONOTONIC);
  int64_t cpu = nanos(CLOCK_THREAD_CPUTIME_ID);
  t->error = runtime_start(t, env, &error);
  cpu = nanos(CLOCK_THREAD_CPUTIME_ID) - cpu;
  wall = nanos(CLOCK_MONOTONIC) - wall;
  process = nanos(CLOCK_PROCESS_CPUTIME_ID) - process;
  printf("GUEST_START wall_ns=%lld cpu_ns=%lld process_cpu_ns=%lld\n",
         (long long)wall, (long long)cpu, (long long)process);
  if (!t->error) {
    t->failed = "verify Guest wrapper registration";
    t->error = prepare_wrappers(t);
  }
#ifdef GW_TEST_SNAPPY_SIGNAL
  if (!t->error) {
    t->failed = "verify SDK entry before ART";
    t->error = snappy_signal_sdk(true);
  }
#endif
  if (!t->error) {
    t->failed = "invoke and retire Guest library";
    t->error = run_payload(env, jar, image);
  }
  if (!t->error) {
    t->failed = "verify Guest wrapper generation";
    t->error = check_wrappers(t);
  }
  if (!t->error) {
    t->failed = "verify SDK diagnostic capability";
    t->error = verify_rpc_profile();
  }
  if (!t->error && t->destroy_vm) {
    t->failed = "destroy HotSpot after Guest quiescence";
    t->error = destroy_after_hooks(vm, &env);
  } else if (!t->error) {
    t->failed = "shutdown SDK runtime";
    t->error = stop_from_other_thread(vm);
    if (!t->error && loader_state() != 0) t->error = EPROTO;
    if (!t->error && stop_guest(env) != EALREADY) {
      t->error = EPROTO;
    }
#ifndef GW_TEST_BOUNDARY_COST
    if (!t->error) {
      jclass payload = (*env)->FindClass(env, "probe/borrowed/Payload");
      jmethodID check = payload ? (*env)->GetStaticMethodID(
                                     env, payload, "checkOwner", "(Z)V")
                                : NULL;
      if (check) (*env)->CallStaticVoidMethod(env, payload, check, JNI_FALSE);
      if (!check || (*env)->ExceptionCheck(env)) t->error = EPROTO;
    }
#endif
#if !defined(GW_TEST_BOUNDARY_COST) && !defined(GW_TEST_ZSTD_JNI_AUDIT)
    if (!t->error && !checked_busy) {
      t->error = EPROTO;
    }
#endif
    printf("BAMBOO_GUEST_RUNTIME stop=%d busy_checked=%d\n", t->error,
           checked_busy);
  }
#ifdef GW_TEST_SNAPPY_SIGNAL
  if (!t->error) {
    t->failed = "verify restored ART kernel entry";
    t->error = snappy_signal_sdk(false);
  }
#endif
  if (t->error) {
    __android_log_print(ANDROID_LOG_ERROR, "GWBorrowedSDK", "%s (%d) %s",
                        t->failed, t->error, error.message);
    if (env && (*env)->ExceptionCheck(env)) {
      (*env)->ExceptionDescribe(env);
    }
  } else {
    t->failed = NULL;
    __android_log_print(ANDROID_LOG_INFO, "GWBorrowedSDK",
                        "PASS pid=%d different_vms=1 closed=5", getpid());
    close(report);
  }
  fflush(stdout);
  return NULL;
}

JNIEXPORT void JNICALL Java_dev_glibcworker_borrowed_Runner_runHotSpot(
    JNIEnv *env, jclass cls, jstring native, jstring aliases, jstring files,
    jboolean interpreted, jboolean destroy_vm) {
  (void)cls;
  struct trial t = {.interpreted = interpreted,
                    .destroy_vm = destroy_vm};
  const jstring strings[] = {native, aliases, files};
  const char **const paths[] = {&t.native, &t.aliases, &t.files};
  for (size_t i = 0; i < 3; i++) {
    *paths[i] = (*env)->GetStringUTFChars(env, strings[i], NULL);
    if (!*paths[i]) {
      break;
    }
  }

  if (t.files && (*env)->GetJavaVM(env, &t.art) == JNI_OK) {
    pthread_t thread;
    t.error = pthread_create(&thread, NULL, run, &t);
    if (t.error) {
      t.failed = "create HotSpot lifecycle thread";
    } else {
      pthread_join(thread, NULL);
    }
  }
  for (size_t i = 0; i < 3 && *paths[i]; i++) {
    (*env)->ReleaseStringUTFChars(env, strings[i], *paths[i]);
  }
  if (t.failed && !(*env)->ExceptionCheck(env)) {
    jclass failure = (*env)->FindClass(env, "java/lang/IllegalStateException");
    char message[160];
    snprintf(message, sizeof message, "%s (%d)", t.failed, t.error);
    if (failure) {
      (*env)->ThrowNew(env, failure, message);
    }
  }
}
