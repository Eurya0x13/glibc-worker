#define _GNU_SOURCE
#include "loader_image.h"
#include "managed-exceptions.h"
#include "shared.h"
#include "../native-carrier/dispositions.h"
#include "vm-start.h"
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "GWDualVM", __VA_ARGS__)
extern long launch_guest(unsigned long, void *, void *);

static struct guest_probe guest;
static JavaVM *hotspot_vm;
static JavaVM *art_vm;
static jclass retained_payload;
static int resumed;
static pid_t art_pid, carrier_tid;
static int witnesses;
static int test_managed, test_mapped, prime_mapped;
static struct action_snapshot baseline, preceding;

struct options {
  int with_guest;
  int destroy;
  int reduced;
  int retained;
};

static uintptr_t carrier_tp;

static const char *owner(void *address) {
  Dl_info d = {0};
  return dladdr(address, &d) && d.dli_fname ? d.dli_fname : "unknown";
}

static void disposition(const char *stage) {
  unsigned long action[8] = {0};
  if (!syscall(SYS_rt_sigaction, SIGSEGV, NULL, action, sizeof(uint64_t))) {
    LOG("DISPOSITION stage=%s signal=SEGV entry=%p module=%s", stage,
        (void *)action[0], owner((void *)action[0]));
  }
}

/* Each query reads the kernel's effective action. dladdr identifies an
 * entry point's image; a before/after change does not identify its writer. */
static int phase(const char *stage, struct action_snapshot *current) {
  if (snapshot(current)) {
    return 1;
  }
  uint64_t delta = difference(&preceding, current);
  for (int n = 1; n <= 64; n++) {
    if (!(delta & (UINT64_C(1) << (n - 1)))) {
      continue;
    }
    const unsigned long *old = preceding.words[n], *now = current->words[n];
    LOG("ACTION_CHANGE pid=%d stage=%s signal=%d "
        "old=%lx,%lx,%lx,%lx new=%lx,%lx,%lx,%lx old_owner=%s new_owner=%s",
        getpid(), stage, n, old[0], old[1], old[2], old[3], now[0], now[1],
        now[2], now[3], owner((void *)old[0]), owner((void *)now[0]));
  }
  LOG("ACTION_PHASE pid=%d tid=%d stage=%s previous=%016llx initial=%016llx",
      getpid(), gettid(), stage, (unsigned long long)delta,
      (unsigned long long)difference(&baseline, current));
  preceding = *current;
  return 0;
}

static int shutdown_vm(void) {
  struct action_snapshot before, after;
  if (phase("pre_destroy", &before)) {
    return 1;
  }
  LOG("DESTROY_BEGIN pid=%d tid=%d", getpid(), gettid());
  jint rc = (*hotspot_vm)->DestroyJavaVM(hotspot_vm);
  LOG("DESTROY_RETURN pid=%d tid=%d status=%d", getpid(), gettid(), rc);
  if (phase("post_destroy", &after)) {
    return 1;
  }
  LOG("DESTROY_SIGNALS pid=%d vs_art=%016llx vs_active=%016llx", getpid(),
      (unsigned long long)difference(&baseline, &after),
      (unsigned long long)difference(&before, &after));
  return rc != JNI_OK;
}

static int start_guest(void) {
  const char *lib = getenv("GW_JAVA_BOOT_LIB");
  char loader[PATH_MAX], service[PATH_MAX], address[32];
  if (snprintf(loader, sizeof loader, "%s/libtrial_loader.so", lib) >=
          (int)sizeof loader ||
      snprintf(service, sizeof service, "%s/libdual_owner.so", lib) >=
          (int)sizeof service ||
      snprintf(guest.module, sizeof guest.module, "%s/libtrial_lz4.so", lib) >=
          (int)sizeof guest.module) {
    return 1;
  }
  snprintf(address, sizeof address, "%lx", (unsigned long)&guest);
  char *args[] = {loader, "--library-path", getenv("GW_DUAL_ALIAS"), service,
                  address};
  guest.physical = physical_tp();
  guest.tid = gettid();

  struct gw_bootstrap_image image;
  size_t size = 2 * 1024 * 1024;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void *sp;
  if (stack == MAP_FAILED || gw_bootstrap_map_checked(loader, &image) ||
      gw_bootstrap_stack_checked(image, stack, size, args, 5, &sp) ||
      launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM,
                   sp, image.entry) <= 0) {
    return 1;
  }
  for (int i = 0; i < 10000 && atomic_load(&guest.ready) == 0; ++i) {
    usleep(1000);
  }
  if (atomic_load(&guest.ready) != 1) {
    LOG("GNU_START failure=%s", guest.error);
    return 1;
  }

  LOG("GNU_START pid=%d carrier_tid=%d jni_hash=%p", getpid(), guest.tid,
      guest.jni_hash);
  return 0;
}

static jint JNICALL witness(JNIEnv *env, jclass cls, jint value) {
  (void)cls;
  JavaVM *vm = NULL;
  if ((*env)->GetJavaVM(env, &vm) || vm == art_vm || vm != hotspot_vm ||
      getpid() != art_pid || gettid() != carrier_tid ||
      physical_tp() != carrier_tp || value != 41) {
    return -1;
  }
  witnesses++;
  LOG("HOTSPOT_CALLBACK pid=%d tid=%d vm=%p jni_owner=%s value=%d", getpid(),
      gettid(), vm, owner((void *)(*env)->GetVersion), value);
  return value + 1;
}

static int jni_failed(JNIEnv *env) {
  if (!(*env)->ExceptionCheck(env)) {
    return 0;
  }
  (*env)->ExceptionDescribe(env);
  (*env)->ExceptionClear(env);
  return 1;
}

static int check_created_vm(void) {
  void *lib = dlopen(getenv("GW_JVM_LIB"), RTLD_NOW | RTLD_NOLOAD);
  jint (*created)(JavaVM **, jsize, jsize *) =
      lib ? dlsym(lib, "JNI_GetCreatedJavaVMs") : NULL;
  JavaVM *vm = NULL;
  jsize count = 0;
  if (!created || created(&vm, 1, &count) || count != 1 || vm != hotspot_vm ||
      vm == art_vm) {
    return 1;
  }
  LOG("HOTSPOT_CREATED pid=%d tid=%d vm=%p creator=%s", getpid(), gettid(), vm,
      owner((void *)created));
  return 0;
}

#define STREAM_HASH UINT64_C(0xdfbf8c98fd3fd3d0)
#define ABC_HASH UINT64_C(0x44bc2cf5ad770999)

/* All per-call samples remain in local memory until the JNI calls return.
 * Logging or consulting dlerror during a sample would add unrelated libc work.
 */
struct tls_sample {
  uintptr_t tp, self;
  int *host_cell, *guest_cell;
  int host_value, guest_value;
};
static struct tls_sample observations[9];
static int next_sample;

static void observe_tls(int index) {
  if (index != next_sample || index < 0 || index > 8) {
    next_sample = -1;
    return;
  }
  struct tls_sample *sample = &observations[index];
  sample->tp = physical_tp();
  sample->guest_cell = guest.guest_errno();
  sample->host_cell = &errno;
  sample->guest_value = *(volatile int *)sample->guest_cell;
  sample->host_value = *(volatile int *)sample->host_cell;
  sample->self = guest.guest_self();
  next_sample++;
}

static void JNICALL checkpoint(JNIEnv *env, jclass cls, jint index) {
  (void)env;
  (void)cls;
  observe_tls(index);
  if (next_sample != index + 1) {
    return;
  }
  if (index == 2) {
    *(volatile int *)observations[index].host_cell = 83;
  } else if (index == 3) {
    *(volatile int *)observations[index].host_cell = observations[2].host_value;
  } else if (index == 6) {
    /* free preserves errno. Give it a fresh canary independent of malloc. */
    *(volatile int *)observations[index].guest_cell = 921;
  }
}

static int stream_tls_check(JNIEnv *env, jclass payload) {
  static const char *const stages[] = {
      "before_java",  "before_one_shot", "after_one_shot",
      "after_init",   "after_update_1",  "after_update_2",
      "after_digest", "after_free",      "after_java"};
  if (next_sample != 9) {
    LOG("STREAM_TRACE_INCOMPLETE samples=%d", next_sample);
    return 1;
  }
  /* Successful allocation has no portable errno value. Observe it directly,
   * keep checking the remaining nonallocating calls, and independently
   * validate the signal-free transport and the sentinel set before free. */
  int init_errno = observations[3].guest_value;
  int valid = 1;
  for (unsigned i = 0; i < sizeof stages / sizeof stages[0]; i++) {
    const struct tls_sample *s = &observations[i];
    int tp = s->tp == carrier_tp, self = s->self == (uintptr_t)guest.token;
    int cell = s->guest_cell == observations[0].guest_cell &&
               s->host_cell == observations[0].host_cell &&
               s->guest_cell != s->host_cell &&
               (uintptr_t)s->guest_cell == guest.logical + guest.errno_offset;
    valid &= tp && self && cell &&
             s->guest_value == (i < 3 ? 197 : (i < 7 ? init_errno : 921));
    LOG("STREAM_TRACE pid=%d stage=%s tp=%d self=%d cells=%d guest_errno=%d "
        "host_errno=%d",
        getpid(), stages[i], tp, self, cell, s->guest_value, s->host_value);
  }
  /* Validate independent writes and a Java round trip separately from the
   * natural errno observed above; this never forgives a binding mismatch. */
  jmethodID echo =
      (*env)->GetStaticMethodID(env, payload, "echoMarker", "(I)I");
  if (!valid || jni_failed(env) || !echo) {
    return 1;
  }
  volatile int *host_cell = &errno, *guest_cell = guest.guest_errno();
  int host_saved = *host_cell, guest_saved = *guest_cell;
  *host_cell = 83;
  *guest_cell = 197;
  int host_isolated = *host_cell == 83;
  *host_cell = 129;
  int guest_isolated = *guest_cell == 197;
  jint echoed = (*env)->CallStaticIntMethod(env, payload, echo, 53);
  int guest_after = *guest_cell;
  *host_cell = host_saved;
  *guest_cell = guest_saved;
  int failed = jni_failed(env) || echoed != 54 || guest_after != 197 ||
               !host_isolated || !guest_isolated;
  LOG("STREAM_ISOLATION pid=%d tid=%d host=%d guest=%d java=%d guest_after=%d",
      getpid(), gettid(), host_isolated, guest_isolated, echoed, guest_after);
  return failed;
}

static int check_stream(JNIEnv *env, jclass payload, int before, int after,
                        int finished) {
  jfieldID field =
      (*env)->GetStaticFieldID(env, payload, "streamEvidence", "[J");
  if (jni_failed(env) || !field) {
    return 1;
  }
  jlongArray result = (*env)->GetStaticObjectField(env, payload, field);
  if (jni_failed(env) || !result || (*env)->GetArrayLength(env, result) != 4) {
    return 1;
  }
  jlong data[4];
  (*env)->GetLongArrayRegion(env, result, 0, 4, data);
  if (jni_failed(env)) {
    return 1;
  }
  LOG("GNU_STREAM_JNI pid=%d tid=%d one_shot=%016llx digest=%016llx "
      "updates=%lld frees=%lld "
      "heap_before=%d heap_after=%d heap_finished=%d",
      getpid(), gettid(), (unsigned long long)data[0],
      (unsigned long long)data[1], (long long)data[2], (long long)data[3],
      before, after, finished);
  return (uint64_t)data[0] != STREAM_HASH || data[0] != data[1] ||
         data[2] != 2 || data[3] != 1 || before != 0 || after != 3 ||
         finished != 4;
}

static int check_payload(JNIEnv *env, int with_guest, int retain) {
  jclass payload = (*env)->FindClass(env, "probe/Payload");
  if (jni_failed(env) || !payload) {
    LOG("FAIL stage=payload-class");
    return 1;
  }
  JNINativeMethod methods[] = {
      {"witness", "(I)I", (void *)witness},
      {"hash", "(Ljava/nio/ByteBuffer;IIJ)J", guest.jni_hash},
      {"XXH64_init", "(J)J", guest.stream_init},
      {"XXH64_update", "(J[BII)V", guest.stream_update},
      {"XXH64_digest", "(J)J", guest.stream_digest},
      {"XXH64_free", "(J)V", guest.stream_free},
      {"checkpoint", "(I)V", (void *)checkpoint}};
  int method_count = guest.stream ? 7 : (with_guest ? 2 : 1);
  if ((*env)->RegisterNatives(env, payload, methods, method_count) != JNI_OK ||
      jni_failed(env)) {
    return 1;
  }
  jmethodID invoke = (*env)->GetStaticMethodID(env, payload, "run", "(ZZ)J");
  if (jni_failed(env) || !invoke) {
    return 1;
  }

  int before = -1;
  int *guest_errno = NULL;
  if (with_guest) {
    if (guest.enter(guest.token, guest.ticket)) {
      return 1;
    }
    guest_errno = guest.guest_errno();
    if (guest.guest_self() != (uintptr_t)guest.token || guest_errno == &errno ||
        (uintptr_t)guest_errno != guest.logical + guest.errno_offset ||
        physical_tp() != carrier_tp) {
      LOG("FAIL stage=guest-tls");
      return 1;
    }
    *guest_errno = 197;
    if (guest.stream) {
      before = guest.heap_state();
      observe_tls(0);
    }
  }
  jlong value = (*env)->CallStaticLongMethod(
      env, payload, invoke, with_guest ? JNI_TRUE : JNI_FALSE,
      guest.stream ? JNI_TRUE : JNI_FALSE);
  if (guest.stream) {
    observe_tls(8);
  }
  int failed = jni_failed(env);
  if (guest.stream && !failed) {
    failed = stream_tls_check(env, payload);
  }
  if (with_guest) {
    int expected_errno = guest.stream ? 921 : 197;
    int tls_ok = guest.guest_self() == (uintptr_t)guest.token &&
                 guest_errno == guest.guest_errno() && guest_errno != &errno &&
                 *guest_errno == expected_errno && physical_tp() == carrier_tp;
    int after = guest.stream ? guest.heap_state() : -1;
    int leave = guest.leave(guest.token, guest.ticket);
    int finish = leave ? -1 : guest.finish_carrier(guest.token, guest.ticket);
    if (guest.stream && !failed && !finish) {
      failed = check_stream(env, payload, before, after, guest.heap_state());
    }
    LOG("GNU_RETURN pid=%d tid=%d hash=%016llx logical_tls=%d leave=%d "
        "finish=%d",
        getpid(), gettid(), (unsigned long long)value, tls_ok, leave, finish);
    failed |= !tls_ok || leave || finish;
  }

  uint64_t expected = guest.stream ? STREAM_HASH : (with_guest ? ABC_HASH : 42);
  failed |= witnesses != 1 || (uint64_t)value != expected;
  if ((*env)->UnregisterNatives(env, payload) || jni_failed(env)) {
    failed = 1;
  }
  if (!failed && retain) {
    retained_payload = (*env)->NewGlobalRef(env, payload);
    if (jni_failed(env) || !retained_payload) {
      failed = 1;
    }
  }
  return failed;
}

static void *carrier(void *context) {
  struct options *options = context;
  int with_guest = options->with_guest;
  JNIEnv *env = NULL;
  carrier_tid = gettid();
  carrier_tp = physical_tp();
  enum domain_vm_mode mode =
      options->reduced ? VM_CHECK_JNI_REDUCED_SIGNALS : VM_CHECK_JNI;
  LOG("HOTSPOT_START pid=%d tid=%d xrs=%d", getpid(), carrier_tid,
      options->reduced);
  if (domain_vm_start(&hotspot_vm, &env, mode) || !env || check_created_vm()) {
    return (void *)1;
  }

  struct action_snapshot current;
  if (phase("vm_created", &current)) {
    return (void *)1;
  }
  disposition("hotspot-started");
  if (test_managed && managed_exceptions(env, hotspot_vm, HOTSPOT_FIRST)) {
    return (void *)1;
  }
  if (test_mapped && managed_mapped_file(env, hotspot_vm, prime_mapped)) {
    return (void *)1;
  }
  if (with_guest && (start_guest() || phase("guest_opened", &current))) {
    return (void *)2;
  }
  int result = check_payload(env, with_guest, options->retained);
  if (phase("payload_returned", &current)) {
    return (void *)1;
  }
  jint detached = (*hotspot_vm)->DetachCurrentThread(hotspot_vm);
  LOG("HOTSPOT_DETACH pid=%d tid=%d status=%d", getpid(), gettid(), detached);
  if (!result && detached == JNI_OK && options->destroy) {
    result = shutdown_vm();
  }
  return (void *)(uintptr_t)(result || detached != JNI_OK);
}

JNIEXPORT jint JNICALL Java_dev_glibcworker_dualvm_Probe_run(
    JNIEnv *env, jclass cls, jint pid, jboolean with_guest, jboolean destroy,
    jboolean reduced, jboolean retained, jboolean stream, jint observation) {
  (void)cls;
  if (hotspot_vm || (*env)->GetJavaVM(env, &art_vm) || !art_vm ||
      pid != getpid()) {
    return 1;
  }
  if (stream && (!DUAL_VM_STREAM_PROVIDER || !retained || !with_guest ||
                 destroy || !reduced)) {
    LOG("FAIL stage=stream-provider");
    return 1;
  }
  if (observation < 0 || observation > 3) {
    return 1;
  }
  test_managed = observation == 1;
  test_mapped = observation >= 2;
  prime_mapped = observation == 3;
  if ((test_managed || test_mapped) &&
      (!retained || !with_guest || !reduced || destroy || stream)) {
    return 1;
  }
  guest.stream = stream == JNI_TRUE;
  art_pid = pid;
  LOG("ART_NATIVE pid=%d tid=%d vm=%p jni_owner=%s", getpid(), gettid(), art_vm,
      owner((void *)(*env)->GetVersion));
  disposition("art");
  if (test_managed && managed_exceptions(env, art_vm, ART_BEFORE)) {
    return 1;
  }
  if (snapshot(&baseline)) {
    return 1;
  }

  preceding = baseline;
  pthread_t thread;
  struct options options = {with_guest == JNI_TRUE, destroy == JNI_TRUE,
                            reduced == JNI_TRUE, retained == JNI_TRUE};
  void *result;
  if (pthread_create(&thread, NULL, carrier, &options) ||
      pthread_join(thread, &result)) {
    return 1;
  }
  if (options.with_guest && !result) {
    atomic_store(&guest.retire, 1);
    for (int i = 0; i < 3500 && !atomic_load(&guest.reaped); i++) {
      usleep(1000);
    }
    int reaped = atomic_load(&guest.reaped);
    LOG("GNU_REAP pid=%d status=%d", getpid(), reaped);
    if (reaped != 1) {
      return 1;
    }
  }
  disposition("returned");
  return (jint)(uintptr_t)result;
}

/* This second native thread starts after ART finishes the workload. Reuse the
 * class reference created by the original JVM, including its Java-side state.
 */
static void *reuse_carrier(void *unused) {
  (void)unused;
  JNIEnv *env = NULL;
  int tid = gettid();
  jint initial =
      (*hotspot_vm)->GetEnv(hotspot_vm, (void **)&env, JNI_VERSION_1_6);
  if (initial != JNI_EDETACHED || getpid() != art_pid || tid == carrier_tid ||
      !retained_payload) {
    return (void *)1;
  }
  jint attached = (*hotspot_vm)->AttachCurrentThread(hotspot_vm, &env, NULL);
  if (attached != JNI_OK || !env) {
    return (void *)1;
  }

  JavaVM *vm = NULL;
  int failed = (*env)->GetJavaVM(env, &vm) || vm != hotspot_vm || vm == art_vm;
  LOG("HOTSPOT_REATTACH pid=%d tid=%d vm=%p initial=%d status=%d", getpid(),
      tid, vm, initial, attached);
  if (test_managed && !failed) {
    failed = managed_exceptions(env, hotspot_vm, HOTSPOT_REATTACHED);
  }
  jmethodID method =
      (*env)->GetStaticMethodID(env, retained_payload, "reuse", "(I)I");
  failed |= jni_failed(env) || !method;
  int challenge = art_pid ^ (tid * 2) ^ carrier_tid ^ 0x35180;
  int result = -1;
  if (!failed) {
    result =
        (*env)->CallStaticIntMethod(env, retained_payload, method, challenge);
    uint32_t previous = (uint32_t)(guest.stream ? STREAM_HASH : ABC_HASH);
    failed =
        jni_failed(env) || result != (int)((challenge ^ previous) & INT32_MAX);
  }

  (*env)->DeleteGlobalRef(env, retained_payload);
  retained_payload = NULL;
  jint detached = (*hotspot_vm)->DetachCurrentThread(hotspot_vm);
  jint final =
      (*hotspot_vm)->GetEnv(hotspot_vm, (void **)&env, JNI_VERSION_1_6);
  LOG("HOTSPOT_REUSED pid=%d tid=%d vm=%p challenge=%d value=%d detach=%d "
      "final=%d",
      getpid(), tid, vm, challenge, result, detached, final);
  return (void *)(uintptr_t)(failed || detached != JNI_OK ||
                             final != JNI_EDETACHED);
}

JNIEXPORT jint JNICALL Java_dev_glibcworker_dualvm_Probe_reuse(JNIEnv *env,
                                                               jclass cls,
                                                               jint pid) {
  (void)cls;
  JavaVM *vm = NULL;
  if (pid != art_pid || getpid() != art_pid || resumed || !retained_payload ||
      (*env)->GetJavaVM(env, &vm) || vm != art_vm) {
    return 1;
  }
  pthread_t thread;
  void *result;
  if (pthread_create(&thread, NULL, reuse_carrier, NULL) ||
      pthread_join(thread, &result) || result) {
    return 1;
  }
  resumed = 1;
  return 0;
}

JNIEXPORT jint JNICALL Java_dev_glibcworker_dualvm_Probe_afterReturn(
    JNIEnv *env, jclass cls, jint pid, jstring marker) {
  (void)cls;
  JavaVM *vm = NULL;
  if (!marker || (*env)->GetJavaVM(env, &vm) || vm != art_vm ||
      pid != getpid() || (*env)->GetStringLength(env, marker) != 3) {
    return -1;
  }
  const jchar *text = (*env)->GetStringChars(env, marker, NULL);
  if (!text) {
    return -1;
  }
  int correct_marker =
      resumed ? (text[0] == 'E' && text[1] == 'N' && text[2] == 'D')
              : (text[0] == 'A' && text[1] == 'R' && text[2] == 'T');
  (*env)->ReleaseStringChars(env, marker, text);
  if (!correct_marker) {
    return -1;
  }
  LOG("%s pid=%d tid=%d vm=%p", resumed ? "ART_AFTER_REUSE" : "ART_JNI_RESUMED",
      getpid(), gettid(), vm);
  return 42;
}

JNIEXPORT jboolean JNICALL Java_dev_glibcworker_dualvm_Probe_checkManaged(
    JNIEnv *env, jclass cls, jboolean last) {
  (void)cls;
  if (!test_managed || !hotspot_vm || !art_vm ||
      resumed != (last == JNI_TRUE)) {
    return JNI_FALSE;
  }
  return managed_exceptions(env, art_vm, last ? ART_FINAL : ART_LIVE)
             ? JNI_FALSE
             : JNI_TRUE;
}
