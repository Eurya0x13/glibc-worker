#define _GNU_SOURCE
#include "loader_image.h"
#include "probe.h"
#include "native-carrier/dispositions.h"
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "GWHostTP", __VA_ARGS__)
#define JNI_NAME(name) Java_dev_glibcworker_hosttp_Probe_##name
extern long launch_guest(unsigned long, void *, void *);
static struct probe p;

struct probe *art_event_probe(void) {
  return &p;
}
static struct sigaction previous;
static uintptr_t outer;
static struct action_snapshot app_before, app_loaded;
static int trace_fd;
static int *host_errno[CARRIERS];
static pthread_t host_self[CARRIERS];
static _Atomic int faults, unexpected, async_hits, control_mode;
static _Atomic int handler_errno[4];
static int control_after[2];
static _Atomic uintptr_t fault_pc, async_pc;
static char module[PATH_MAX], snappy[PATH_MAX], ie[PATH_MAX];

static uintptr_t kernel_handler(void) {
  unsigned long action[16] = {0};
  if (syscall(SYS_rt_sigaction, SIGSEGV, NULL, action, sizeof(uint64_t))) {
    return 0;
  }
  return action[0];
}

static void signal_handler(int signo, siginfo_t *info, void *context) {
  struct carrier *c = &p.carrier[0];
  uintptr_t pc = ((ucontext_t *)context)->uc_mcontext.pc;
  int in_hash = pc >= p.hash_entry && pc - p.hash_entry < p.hash_size;
  int tid = syscall(SYS_gettid);
  uint64_t trace[] = {signo,
                      (int64_t)info->si_code,
                      tid,
                      c->tid,
                      physical_tp(),
                      c->physical,
                      pc,
                      pc - p.libc_base,
                      (uintptr_t)info->si_addr,
                      pc - p.hash_entry,
                      physical_tp() == c->physical ? errno : 0};
  if (signo != SIGSEGV || physical_tp() != c->physical || tid != c->tid ||
      &errno != host_errno[0] || pthread_self() != host_self[0]) {
    (void)write(trace_fd, trace, sizeof trace);
    _exit(119);
  }

  if (atomic_load(&control_mode)) {
    if (info->si_code == SEGV_ACCERR && info->si_addr == p.fault_page) {
      atomic_store(&handler_errno[0], errno);
      if (syscall(SYS_mprotect, p.fault_page, p.page_size, PROT_READ)) {
        _exit(122);
      }
      return;
    }
    if (info->si_code == SI_TKILL && info->si_pid == getpid()) {
      atomic_store(&handler_errno[1], errno);
      return;
    }
    _exit(123);
  }

  if (info->si_code == SEGV_ACCERR && in_hash &&
      (uintptr_t)info->si_addr - (uintptr_t)p.fault_page < p.page_size) {
    atomic_store(&handler_errno[2], errno);
    atomic_store(&fault_pc, pc);
    if (atomic_fetch_add(&faults, 1) ||
        syscall(SYS_mprotect, p.fault_page, p.page_size, PROT_READ)) {
      _exit(120);
    }
    return; /* Retry the original load with its original PC and registers. */
  }

  if (info->si_code == SI_TKILL && info->si_pid == getpid()) {
    if (in_hash) {
      atomic_store(&handler_errno[3], errno);
      atomic_store(&async_pc, pc);
      atomic_fetch_add(&async_hits, 1);
      atomic_store(&p.sampled, 1);
    }
    return;
  }
  atomic_store(&unexpected, 1);
  (void)write(trace_fd, trace, sizeof trace);
  _exit(121);
}

static int wait_for(_Atomic int *state) {
  for (int i = 0; i < 15000; i++) {
    int value = atomic_load(state);
    if (value) {
      return value;
    }
    usleep(1000);
  }
  return 0;
}

struct callback {
  JNIEnv *env;
  jclass type;
  jmethodID method;
};

static int call_java(void *arg) {
  struct callback *cb = arg;
  int saved = errno;
  struct timespec before, after;
  clock_gettime(CLOCK_BOOTTIME, &before);
  if (p.window.enabled) {
    atomic_store(&p.window.callback_pending, 1);
  }
  int value =
      (*cb->env)->CallStaticIntMethod(cb->env, cb->type, cb->method, 41);
  clock_gettime(CLOCK_BOOTTIME, &after);
  int failed = (*cb->env)->ExceptionCheck(cb->env);
  LOG("managed_callback tid=%d begin_boot_ns=%lld end_boot_ns=%lld result=%d",
      gettid(), (long long)before.tv_sec * 1000000000 + before.tv_nsec,
      (long long)after.tv_sec * 1000000000 + after.tv_nsec, value);
  errno = saved;
  return failed ? -1 : value;
}

static int start(const char *dir, const char *aliases) {
  char loader[PATH_MAX], service[PATH_MAX], arg[32];
  snprintf(loader, sizeof loader, "%s/libtrial_loader.so", dir);
  snprintf(service, sizeof service, "%s/libtrial_service.so", dir);
  snprintf(module, sizeof module, "%s/libtrial_lz4.so", dir);
  snprintf(arg, sizeof arg, "%lx", (unsigned long)&p);
  char *arguments[] = {loader, "--library-path", (char *)aliases, service, arg};

  snprintf(snappy, sizeof snappy, "%s/libtrial_snappy.so", dir);
  snprintf(ie, sizeof ie, "%s/libtrial_ie.so", dir);
  p.ie = ie;
  p.snappy = snappy;
  p.module = module;
  p.java = call_java;
  p.page_size = sysconf(_SC_PAGESIZE);
  p.hash_size = HASH_SYMBOL_SIZE;
  if (!p.page_size || p.page_size > HASH_BYTES) {
    return 0;
  }
  p.sample =
      mmap(NULL, HASH_BYTES, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  p.fault_page =
      mmap(NULL, p.page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  size_t stack_size = 2 * 1024 * 1024;
  void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p.sample == MAP_FAILED || p.fault_page == MAP_FAILED ||
      stack == MAP_FAILED) {
    return 0;
  }
  char trace[PATH_MAX];
  snprintf(trace, sizeof trace, "%s/last-signal.bin", aliases);
  trace_fd = open(trace, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
  if (trace_fd < 0) {
    return 0;
  }
  if (snapshot(&app_before)) {
    return 0;
  }
  if (!CARRIERS_ONLY && app_before.words[64][0] != (uintptr_t)SIG_DFL) {
    LOG("GNU baseline would replace the existing registration for signal 64");
    return 0;
  }
  for (int n = 1; n <= 64; n++) {
    uintptr_t entry = app_before.words[n][0];
    if (entry <= 1) {
      continue;
    }
    Dl_info d = {0};
    dladdr((void *)entry, &d);
    LOG("arm64_action n=%d owner=%s", n, d.dli_fname ? d.dli_fname : "unknown");
  }
  outer = kernel_handler();
  struct gw_bootstrap_image image;
  void *sp;
  int error = gw_bootstrap_map_checked(loader, &image);
  if (!error) {
    error =
        gw_bootstrap_stack_checked(image, stack, stack_size, arguments, 5, &sp);
  }
  if (error ||
      launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM,
                   sp, image.entry) <= 0 ||
      wait_for(&p.ready) != 1) {
    LOG("bootstrap failed error=%d owner=%s", error, p.error);
    return 0;
  }

  if (snapshot(&app_loaded)) {
    return 0;
  }
  struct sigaction a = {.sa_sigaction = signal_handler,
                        .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigemptyset(&a.sa_mask);
  Dl_info image_info = {0};
  if (!outer || !dladdr((void *)outer, &image_info) || !image_info.dli_fname) {
    return 0;
  }
  LOG("kernel SIGSEGV owner=%s page_size=%zu hash_extent=%zu",
      image_info.dli_fname, p.page_size, p.hash_size);
  return strstr(image_info.dli_fname, "libsigchain.so") &&
         !sigaction(SIGSEGV, &a, &previous) && kernel_handler() == outer;
}

JNIEXPORT jboolean JNICALL JNI_NAME(start)(JNIEnv *env, jclass cls, jstring lib,
                                           jstring aliases, jclass original) {
  (void)cls;
  const char *dir = (*env)->GetStringUTFChars(env, lib, NULL);
  if (!dir) {
    return JNI_FALSE;
  }
  const char *path = (*env)->GetStringUTFChars(env, aliases, NULL);
  int ok = path && start(dir, path);
  if (ok) {
    JNINativeMethod entry = {"hash", "(Ljava/nio/ByteBuffer;IIJ)J", p.jni_hash};
    ok = (*env)->RegisterNatives(env, original, &entry, 1) == JNI_OK;
  }
  if (path) {
    (*env)->ReleaseStringUTFChars(env, aliases, path);
  }
  (*env)->ReleaseStringUTFChars(env, lib, dir);
  return ok;
}

JNIEXPORT jint JNICALL JNI_NAME(carrier)(JNIEnv *env, jclass cls, jint i) {
  if (i < 0 || i >= CARRIERS) {
    return 10;
  }
  struct carrier *c = &p.carrier[i];
  struct callback cb = {
      env, cls, (*env)->GetStaticMethodID(env, cls, "afterSignal", "(I)I")};
  if (!cb.method) {
    return 18;
  }
  c->callback_arg = &cb;
  c->physical = physical_tp();
  c->tid = gettid();
  host_self[i] = pthread_self();
  host_errno[i] = &errno;
  c->host_errno_addr = host_errno[i];
  if (i == 0) {
    atomic_store(&control_mode, 1);
    *c->host_errno_addr = 73;
    (void)*(volatile unsigned char *)p.fault_page;
    control_after[0] = *c->host_errno_addr;
    if (mprotect(p.fault_page, p.page_size, PROT_NONE)) {
      return 16;
    }
    *c->host_errno_addr = control_after[0];
    if (syscall(SYS_tgkill, getpid(), c->tid, SIGSEGV)) {
      return 17;
    }
    control_after[1] = *c->host_errno_addr;
    atomic_store(&control_mode, 0);
    LOG("bionic_control fault_entry=%d fault_after=%d async_entry=%d "
        "async_after=%d",
        atomic_load(&handler_errno[0]), control_after[0],
        atomic_load(&handler_errno[1]), control_after[1]);
  }
  atomic_store(&c->announced, 1);
  if (wait_for(&p.registered) != 1) {
    LOG("registration error: %s", p.error);
    return 11;
  }

  if (i == 0) {
    struct action_snapshot admitted;
    if (snapshot(&admitted)) {
      return 19;
    }
    uint64_t load_delta = difference(&app_before, &app_loaded);
    uint64_t adoption_delta = difference(&app_loaded, &admitted);
    LOG("action_delta boot=%016llx admission=%016llx",
        (unsigned long long)load_delta, (unsigned long long)adoption_delta);
    if (load_delta ||
        adoption_delta != (CARRIERS_ONLY ? 0 : UINT64_C(1) << 63)) {
      atomic_store(&p.cancelled, 1);
      return 20;
    }
  }
  errno = 73 + i;
  int rc = p.enter ? p.enter((void *)c->token, c->ticket) : 0;
  if (!rc) {
    rc = p.run(&p, i);
    if (p.leave && p.leave((void *)c->token, c->ticket)) {
      rc = 21;
    }
  }
  if (rc) {
    atomic_store(&p.cancelled, 1);
  }
  int saved_errno = *c->host_errno_addr;
  if (physical_tp() != c->physical || pthread_self() != host_self[i] ||
      saved_errno != (i ? 74 : control_after[1]) ||
      c->guest_errno == (uintptr_t)host_errno[i]) {
    rc = 12;
  }
  LOG("carrier=%d tid=%d rc=%d tp_match=%d pthread_match=%d "
      "distinct_pthread=%d "
      "errno_offset_match=%d snappy_tls_match=%d ie_uses_physical=%d "
      "strtol_errno=%d guest_errno=%d host_errno=%d",
      i, c->tid, rc,
      c->physical == c->guest_tp && c->returned_tp == c->physical,
      c->guest_self == c->token, c->guest_self != (uintptr_t)host_self[i],
      c->guest_errno == c->logical + p.errno_offset,
      c->cxx_tls == c->logical + p.cxx_offset,
      c->ie_address == c->physical + p.ie_offset, c->written_errno,
      c->final_errno, saved_errno);
  if (c->guest_self == (uintptr_t)host_self[i]) {
    return 13;
  }

  if (i == 1 && !rc) {
    if (wait_for(&p.sampling) != 1) {
      return 14;
    }
    for (int n = 0; n < 5000 && !atomic_load(&p.sampled); n++) {
      if (syscall(SYS_tgkill, getpid(), p.carrier[0].tid, SIGSEGV)) {
        return 15;
      }
      usleep(100);
    }
  }
  if (i == 1) {
    atomic_store(&p.signal_sender_done, 1);
  }
  if (p.finish && !rc && p.finish((void *)c->token, c->ticket)) {
    return 22;
  }
  return rc;
}

JNIEXPORT jboolean JNICALL JNI_NAME(verify)(JNIEnv *env, jclass cls,
                                            jclass original) {
  if (p.window.enabled) {
    LOG("art_resume tls_before_java=%d tls_after_java=%d callback=%d",
        p.window.tls_before_java, p.window.tls_after_java, p.java_result);
  }
  int unregistered = (*env)->UnregisterNatives(env, original) == JNI_OK;
  LOG("gnu_jni_unregistered=%d", unregistered);
  (void)cls;
  LOG("guest_signal_errno pre_fault=%d fault_entry=%d post_fault=%d "
      "async_entry=%d java_after_resume=%d",
      p.pre_fault_errno, atomic_load(&handler_errno[2]), p.post_fault_errno,
      atomic_load(&handler_errno[3]), p.java_result);
  int restored =
      !sigaction(SIGSEGV, &previous, NULL) && kernel_handler() == outer;
  LOG("signals faults=%d async_hits=%d fault_pc_offset=%lu async_pc_offset=%lu "
      "hash_page=%016llx hash_sample=%016llx restored=%d",
      atomic_load(&faults), atomic_load(&async_hits),
      (unsigned long)(atomic_load(&fault_pc) - p.hash_entry),
      (unsigned long)(atomic_load(&async_pc) - p.hash_entry),
      (unsigned long long)p.actual_page, (unsigned long long)p.actual_sample,
      restored);
  if (p.finish && restored && unregistered) {
    atomic_store(&p.retire, 1);
    int reaped = wait_for(&p.reaped);
    LOG("gnu_carriers_reaped=%d", reaped == 1 ? CARRIERS : 0);
    if (reaped != 1) {
      return JNI_FALSE;
    }
  }
  return restored && unregistered && p.pre_fault_errno == 73 &&
         atomic_load(&handler_errno[2]) == atomic_load(&handler_errno[0]) &&
         p.post_fault_errno == control_after[0] &&
         atomic_load(&handler_errno[3]) == atomic_load(&handler_errno[1]) &&
         !atomic_load(&unexpected) && atomic_load(&faults) == 1 &&
         atomic_load(&async_hits) > 0 &&
         p.carrier[0].guest_errno != p.carrier[1].guest_errno &&
         p.carrier[0].cxx_tls != p.carrier[1].cxx_tls &&
         p.carrier[0].token != p.carrier[1].token;
}
