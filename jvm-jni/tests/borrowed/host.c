#define _GNU_SOURCE
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "dlopen_backend.h"
#include "loader_backend.h"
#include "runtime_bridge.h"
#include "rpc_metrics.h"
#include "jvm_adapter.h"
#include "jni_vm_adapter.h"
#include "profile.h"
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
#include <time.h>
#endif

struct trial {
  JavaVM *art;
  jboolean original_stubs;
  const char *native, *aliases, *files;
  const char *failed;
  int error;
};

static int report = -1;

#ifdef GW_TEST_BAMBOO_STUBS
/* Test-only control. Both arms load identical binaries in fresh processes.
 * Remove the table before the first Guest binding, then restore it after
 * retiring every Guest module so the normal shutdown can release it. */
typedef const struct gw_jni_guest_stubs_v1 *StubTable;
static jint (*exchange_stubs)(StubTable, StubTable);
static jlong (*wrapper_count)(void);
static StubTable stubs;
static jlong initial_wrappers;

static int prepare_wrappers(jboolean original) {
  stubs = gw_jni_get_guest_stubs_v1();
  exchange_stubs = dlsym(RTLD_DEFAULT, "JVM_BambooExchangeGuestStubsV1");
  wrapper_count = dlsym(RTLD_DEFAULT, "JVM_BambooGuestWrapperCountV1");
  if (!stubs || !exchange_stubs || !wrapper_count) return ENOSYS;
  struct gw_jni_guest_stubs_v1 other = *stubs;
  if (exchange_stubs(NULL, stubs) != JNI_ERR ||
      exchange_stubs(&other, NULL) != JNI_ERR) return EPROTO;
  if (original && exchange_stubs(stubs, NULL) != JNI_OK) return EPROTO;
  initial_wrappers = wrapper_count();
  return 0;
}

static int check_wrappers(jboolean original) {
  jlong generated = wrapper_count() - initial_wrappers;
  printf("BAMBOO_GUEST_WRAPPERS enabled=%d generated=%lld\n",
         !original, (long long)generated);
  if (original && exchange_stubs(NULL, stubs) != JNI_OK) return EPROTO;
  return (original ? generated == 0 : generated > 0) ? 0 : EPROTO;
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
      {"reportDescriptor", "()I", report_descriptor},
      {"unloaded", "()I", unloads},
      {"mappedImage", "(Ljava/lang/String;)Z", mapped},
      {"retireCarrier", "()I", retire},
      {"lastGuestHandle", "()J", last_guest_handle},
      {"lookupLoaded", "(J)Z", lookup_loaded},
      {"retiredGuestHandle", "(J)Z", retired_guest_handle},
      {"bufferAddress", "(Ljava/nio/ByteBuffer;)J", buffer_address},
      {"pointerAuditEnabled", "()Z", pointer_audit_enabled},
#ifdef GW_TEST_BOUNDARY_COST
      {"boundaryUsage", "([J)V", boundary_usage},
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
#elif defined(GW_TEST_BOUNDARY_COST)
                                "runBoundaryCost",
#else
                                "run",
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

#ifdef GW_TEST_BORROWED_X18
static int prepare_vm_signals(JNIEnv *env, const char *readable_file) {
  jclass cls = (*env)->FindClass(env, "dev/glibc/worker/JvmAdapter");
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
#endif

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
      .flags = GW_HOST_VM_ADAPTER,
      .native_directory = t->native,
      .image_catalog = catalog,
  };
  struct gw_host_runtime_config runtime = {
#ifdef GW_TEST_BORROWED_X18
      .version = GW_HOST_RUNTIME_CONFIG_V3,
      .borrowed_options = GW_HOST_BORROWED_X18,
#else
      .version = GW_HOST_RUNTIME_CONFIG_V2,
#endif
      .size = sizeof runtime,
      .backend = GW_EXECUTION_BORROWED_CARRIER,
      .loader_path = loader,
      .library_path = libraries,
      .service_path = service,
      .bridge = &bridge,
  };
  int rc = gw_jvm_jni_set_profile(&profile, error);
  return rc == GW_OK ? gw_host_runtime_start(env, &runtime) : EPROTO;
}

static int verify_rpc_profile(void) {
  int (*snapshot)(struct gw_rpc_breakdown *, size_t) =
      dlsym(RTLD_DEFAULT, "gw_rpc_breakdown_snapshot");
#if GW_TEST_RPC_PROFILE
  struct gw_rpc_breakdown profile;
  if (!snapshot || snapshot(&profile, sizeof profile) ||
      profile.abi_version != GW_RPC_BREAKDOWN_ABI || !profile.enabled ||
      !profile.host[GW_RPC_HOST_COMMAND_PACK].calls ||
      !profile.guest[GW_RPC_GUEST_NATIVE_EXECUTE].calls ||
      !profile.guest[GW_RPC_GUEST_RPC_PACK].calls) {
    return EPROTO;
  }
#else
  if (snapshot) {
    return EPROTO;
  }
#endif
  return 0;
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
#ifdef GW_TEST_BOUNDARY_COST
  const enum domain_vm_mode mode = VM_BENCHMARK_EMBEDDED;
#else
  const enum domain_vm_mode mode = VM_CHECK_JNI_EMBEDDED;
#endif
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

#ifdef GW_TEST_BORROWED_X18
  t->failed = "initialize HotSpot external signal registrations";
  t->error = prepare_vm_signals(env, jar);
  if (t->error) {
    (*env)->ExceptionDescribe(env);
    return NULL;
  }
#endif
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
  t->error = runtime_start(t, env, &error);
#ifdef GW_TEST_BAMBOO_STUBS
  if (!t->error) {
    t->failed = "verify Guest wrapper registration";
    t->error = prepare_wrappers(t->original_stubs);
  }
#endif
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
#ifdef GW_TEST_BAMBOO_STUBS
  if (!t->error) {
    t->failed = "verify Guest wrapper generation";
    t->error = check_wrappers(t->original_stubs);
  }
#endif
  if (!t->error) {
    t->failed = "verify SDK diagnostic capability";
    t->error = verify_rpc_profile();
  }
  if (!t->error) {
    t->failed = "shutdown SDK runtime";
    t->error = gw_host_runtime_shutdown();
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
    if ((*env)->ExceptionCheck(env)) {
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
    jboolean original_stubs) {
  (void)cls;
  struct trial t = {.original_stubs = original_stubs};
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
