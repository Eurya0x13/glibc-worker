#define _GNU_SOURCE
#include "host-carrier-fault.h"
#include "host_fault_chain.h"
#include "signal-stack.h"
#include <android/log.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

extern long gw_fault_read(const void *);
extern long gw_fault_illegal(const void *);
extern long gw_fault_breakpoint(const void *);
extern long gw_fault_floating(const void *);
extern long gw_fault_floating_control(const void *);
extern long gw_fault_syscall(const void *);
extern const char gw_fault_read_pc[], gw_fault_read_resume[];
extern const char gw_fault_illegal_pc[], gw_fault_illegal_resume[];
extern const char gw_fault_breakpoint_pc[], gw_fault_breakpoint_resume[];
extern const char gw_fault_floating_pc[], gw_fault_floating_resume[];
extern const char gw_fault_floating_control_pc[];
extern const char gw_fault_syscall_pc[];

#if defined(__x86_64__)
#define BREAKPOINT_CODE SI_KERNEL
/* https://github.com/torvalds/linux/blob/v6.12/arch/x86/kernel/traps.c */
#define ILLEGAL_CODE ILL_ILLOPN
#else
#define BREAKPOINT_CODE TRAP_BRKPT
#define ILLEGAL_CODE ILL_ILLOPC
#endif

struct probe {
  int number, code;
  long (*access)(const void *);
  const char *pc, *resume;
};

static const struct probe probes[] = {
    {SIGSEGV, SEGV_ACCERR, gw_fault_read, gw_fault_read_pc,
     gw_fault_read_resume},
    {SIGBUS, BUS_ADRERR, gw_fault_read, gw_fault_read_pc, gw_fault_read_resume},
    {SIGILL, ILLEGAL_CODE, gw_fault_illegal, gw_fault_illegal_pc,
     gw_fault_illegal_resume},
    {SIGTRAP, BREAKPOINT_CODE, gw_fault_breakpoint, gw_fault_breakpoint_pc,
     gw_fault_breakpoint_resume},
    {SIGFPE, FPE_FLTINV, gw_fault_floating, gw_fault_floating_pc,
     gw_fault_floating_resume},
    {SIGSYS, SYS_SECCOMP, gw_fault_syscall, gw_fault_syscall_pc,
     gw_fault_syscall_pc},
};
#if defined(__aarch64__)
static const struct probe floating_control = {
    SIGFPE, FPE_FLTINV, gw_fault_floating_control, gw_fault_floating_control_pc,
    gw_fault_floating_control_pc};
#endif

struct downstream {
  struct sigaction action;
  uint64_t original_kernel[4];
  uintptr_t physical;
  int tid;
  const struct probe *probe;
  _Atomic int active, host, external, mapped_fault;
};

/* One immutable predecessor per signal. Even after restoring its kernel
 * action, a frame already selected by the kernel may enter this trampoline. */
static struct downstream routes[65];

static void forward(int number, siginfo_t *info, void *frame,
                    const struct sigaction *old) {
  if (old->sa_handler == SIG_DFL) {
    if (sigaction(number, old, NULL)) {
      _exit(125);
    }
    /* A synchronous instruction will fault again with the original PC. */
    if (info->si_code <= 0 &&
        syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), number)) {
      _exit(125);
    }
  } else if (old->sa_handler != SIG_IGN) {
    if (old->sa_flags & SA_SIGINFO) {
      old->sa_sigaction(number, info, frame);
    } else {
      old->sa_handler(number);
    }
  }
}

static int same_carrier(const struct downstream *route) {
  return route->physical == (uintptr_t)__builtin_thread_pointer() &&
         route->tid == gettid();
}

/* A witness below the candidate Guest route observes one real Host fault
 * and one externally sent signal. All unrelated events retain the captured
 * ART/HotSpot or native downstream action. */
static void host_witness(int number, siginfo_t *info, void *frame) {
  struct downstream *route = &routes[number];
  ucontext_t *context = frame;
  if (atomic_load_explicit(&route->active, memory_order_acquire) &&
      same_carrier(route)) {
    if (info->si_code == route->probe->code &&
        gw_signal_interrupted_pc(context) == (uintptr_t)route->probe->pc) {
      gw_signal_set_pc(context, (uintptr_t)route->probe->resume);
      atomic_fetch_add(&route->host, 1);
      return;
    }
    if (info->si_code == SI_TKILL && info->si_pid == getpid()) {
      atomic_fetch_add(&route->external, 1);
      return;
    }
    if (number == SIGBUS && info->si_code == BUS_ADRERR) {
      atomic_fetch_add(&route->mapped_fault, 1);
    }
  }
  forward(number, info, frame, &route->action);
}

static int dispatch_guest(int number, siginfo_t *info, void *frame,
                          void *opaque) {
  struct carrier_fault_sample *sample = opaque;
  return sample->dispatch(number, info, frame) == 0;
}

static int kernel_action(int number, uint64_t action[4]) {
  return syscall(SYS_rt_sigaction, number, NULL, action, sizeof(uint64_t))
             ? errno
             : 0;
}

static int set_route(int number, struct downstream *route) {
  if (sigaction(number, NULL, &route->action)) {
    return errno;
  }
  if (route->action.sa_flags & SA_RESETHAND) {
    return ENOTSUP;
  }

  struct sigaction selected = route->action;
  selected.sa_sigaction = host_witness;
  selected.sa_flags |= SA_SIGINFO;
  return sigaction(number, &selected, NULL) ? errno : 0;
}

static int restore_route(int number, const struct downstream *route,
                         const uint64_t expected[4]) {
  struct sigaction current;
  if (sigaction(number, NULL, &current)) {
    return errno;
  }
  if (!(current.sa_flags & SA_SIGINFO) ||
      current.sa_sigaction != host_witness) {
    return EBUSY;
  }
  if (sigaction(number, &route->action, NULL)) {
    return errno;
  }

  uint64_t actual[4];
  int error = kernel_action(number, actual);
  return error ? error : memcmp(actual, expected, sizeof actual) ? EPROTO : 0;
}

int host_carrier_fault_install(int number) {
  if (number < 1 || number > 64) {
    return EINVAL;
  }

  struct downstream *route = &routes[number];
  route->physical = (uintptr_t)__builtin_thread_pointer();
  route->tid = gettid();
  /* ART is already running. HotSpot will see this action during its own
   * installation and retain it as the chained predecessor.
   * https://docs.oracle.com/en/java/javase/17/vm/signal-chaining.html */
  int error = kernel_action(number, route->original_kernel);
  if (!error) {
    error = set_route(number, route);
    if (!error &&
        route->original_kernel[0] != (uintptr_t)route->action.sa_sigaction) {
      uint64_t installed[4];
      error = kernel_action(number, installed);
      if (!error &&
          memcmp(installed, route->original_kernel, sizeof installed)) {
        error = EPROTO;
      }
      if (error) {
        restore_route(number, route, route->original_kernel);
      }
    }
    if (!error) {
      error = gw_host_fault_chain_install(number);
      if (error) {
        restore_route(number, route, route->original_kernel);
      }
    }
  }
  return error;
}

int host_carrier_fault_release(int number) {
  int retained;
  int error = gw_host_fault_chain_close(number, &retained);
  return error || retained ? error
                           : restore_route(number, &routes[number],
                                           routes[number].original_kernel);
}

static int map_fault(struct carrier_fault_sample *sample, size_t bytes) {
  if (sample->number == SIGSEGV) {
    sample->address =
        mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return sample->address == MAP_FAILED ? errno : 0;
  }
  if (sample->number != SIGBUS) {
    return 0;
  }

  int fd = syscall(SYS_memfd_create, "gw-fault-test", 0);
  if (fd < 0) {
    return errno;
  }

  /* A mapping established over an empty file faults on access. */
  sample->address = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
  int error = sample->address == MAP_FAILED ? errno : 0;
  close(fd);
  return error;
}

static int enable_syscall_probe(uintptr_t guest, uintptr_t host) {
  const unsigned ip = offsetof(struct seccomp_data, instruction_pointer);
  /* Trap the fixture's two getppid instructions only. The carrier retains
   * all existing Android filters and every other call takes the allow path. */
  struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 10),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip + 4),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(guest >> 32), 0, 3),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)guest, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip + 4),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(host >> 32), 0, 3),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)host, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog program = {.len = sizeof filter / sizeof *filter,
                               .filter = filter};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) ||
      prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program)) {
    return errno;
  }
  return 0;
}

static int exercise(struct session *p, struct downstream *route) {
  struct carrier_fault_sample *sample = &p->carrier_fault;
  int error = p->carrier.enter(p->carrier.token, p->carrier.ticket);
  if (error) {
    return error;
  }

  int *guest_errno = p->carrier.errno_slot();
  *guest_errno = EDOM;
  const siginfo_t guest_packet = {.si_signo = sample->number,
                                  .si_code = sample->code,
                                  .si_addr = (void *)sample->pc};
  const struct gw_host_fault_route_config config = {
      .begin = sample->pc,
      .end = sample->pc + sizeof(uint32_t),
      .dispatch = dispatch_guest,
      .context = sample,
  };
  struct gw_host_fault_route *installed;
  error = gw_host_fault_chain_publish(sample->number, &config, &installed);
  if (error) {
    return p->carrier.leave(p->carrier.token, p->carrier.ticket) ? EOWNERDEAD
                                                                 : error;
  }

  errno = EPIPE;
  int saved = errno;
  long result =
      sample->access(sample->injected ? &guest_packet : sample->address);
  int host_error = errno, guest_error = *guest_errno;
  /* ART can change bionic errno on entry. HotSpot saves that interim value
   * across its chained call, so restore Host errno at the Guest boundary. */
  errno = saved;
  int valid = result == 83 && errno == EPIPE && guest_error == ERANGE &&
              atomic_load(&sample->handled) == 1;
  if (!valid) {
    __android_log_print(ANDROID_LOG_ERROR, "GWEmbedded",
                        "fault return=%ld host_errno=%d guest_errno=%d", result,
                        host_error, guest_error);
  }
  if (valid) {
    int sent = pthread_kill(pthread_self(), sample->number);
    valid = !sent && atomic_load(&route->external) == 1 &&
            atomic_load(&sample->handled) == 1;
    if (!valid) {
      __android_log_print(ANDROID_LOG_ERROR, "GWEmbedded",
                          "external fault send error=%d", sent);
    }
  }
  for (int attempt = 0; attempt < 1000; ++attempt) {
    error = gw_host_fault_chain_retire(installed);
    if (error != EBUSY) {
      break;
    }
    usleep(1000);
  }
  if (error) {
    return EOWNERDEAD;
  }
  error = p->carrier.leave(p->carrier.token, p->carrier.ticket);
  if (error || !valid) {
    return error ? error : EPROTO;
  }

  const siginfo_t host_packet = {.si_signo = sample->number,
                                 .si_code = sample->code,
                                 .si_addr = (void *)route->probe->pc};
  return route->probe->access(sample->injected ? &host_packet
                                               : sample->address) == 83 &&
                 atomic_load(&route->host) == 1
             ? 0
             : EPROTO;
}

#if defined(__aarch64__)
static int floating_trap_probe(int *supported) {
  const uint64_t ioe = UINT64_C(1) << 8;
  uint64_t saved, original_status, observed, status = 0;
  __asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr"
                   : "=r"(saved), "=r"(original_status));
  __asm__ volatile("msr fpcr, %1\n\tisb\n\tmrs %0, fpcr"
                   : "=r"(observed)
                   : "r"(saved | ioe));
  *supported = !!(observed & ioe);

  /* An implementation may make FPCR.IOE read as zero and ignore writes.
   * Verify the real invalid instruction sets the sticky FPSR.IOC bit.
   * https://support.arm.com/documentation/ddi0601/2023-12/AArch64-Registers/FPCR--Floating-point-Control-Register
   */
  if (!*supported) {
    __asm__ volatile("msr fpsr, xzr");
    gw_fault_floating(NULL);
    __asm__ volatile("mrs %0, fpsr" : "=r"(status));
  }
  __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb"
                   :
                   : "r"(saved), "r"(original_status));
  __android_log_print(ANDROID_LOG_INFO, "GWEmbedded",
                      "CARRIER_FPE_CAPS pid=%d tid=%d ioe=%d ioc=%d", getpid(),
                      gettid(), *supported, !!(status & 1));
  return *supported || (status & 1) ? 0 : EPROTO;
}

static int exercise_floating(struct session *p, struct downstream *route) {
  const uint64_t ioe = UINT64_C(1) << 8;
  uint64_t saved, status;
  __asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(saved), "=r"(status));
  __asm__ volatile("msr fpcr, %0\n\tisb" : : "r"(saved | ioe));
  int error = exercise(p, route);
  __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb"
                   :
                   : "r"(saved), "r"(status));
  return error;
}
#endif

static int check_hotspot_mapping(JNIEnv *env, jclass mapped,
                                 const struct downstream *route) {
  jmethodID check =
      (*env)->GetStaticMethodID(env, mapped, "check", "()Ljava/lang/String;");
  jstring result =
      check ? (*env)->CallStaticObjectMethod(env, mapped, check) : NULL;
  if ((*env)->ExceptionCheck(env)) {
    jthrowable exception = (*env)->ExceptionOccurred(env);
    (*env)->ExceptionClear(env);
    jclass type = (*env)->GetObjectClass(env, exception);
    jmethodID to_string =
        (*env)->GetMethodID(env, type, "toString", "()Ljava/lang/String;");
    result =
        to_string ? (*env)->CallObjectMethod(env, exception, to_string) : NULL;
    if (result && !(*env)->ExceptionCheck(env)) {
      const char *detail = (*env)->GetStringUTFChars(env, result, NULL);
      if (detail) {
        __android_log_print(ANDROID_LOG_ERROR, "GWEmbedded",
                            "Mapped-file test: %s", detail);
        (*env)->ReleaseStringUTFChars(env, result, detail);
      }
    }
    return EPROTO;
  }
  if (!result) {
    return EPROTO;
  }

  const char *text = (*env)->GetStringUTFChars(env, result, NULL);
  if (!text) {
    return EPROTO;
  }
  /* The VM may handle the mapping fault before the witness, or after the
   * witness forwards it to the saved action. Both routes end in Java. */
  int downstream = atomic_load(&route->mapped_fault);
  int valid = !strcmp(text,
                      "mapped-before=90 truncated=0 "
                      "caught=java.lang.InternalError mapped-after=107") &&
              downstream <= 1;
  if (!valid) {
    __android_log_print(ANDROID_LOG_ERROR, "GWEmbedded",
                        "Mapped-file result: %s downstream=%d", text,
                        downstream);
  }
  (*env)->ReleaseStringUTFChars(env, result, text);
  if (valid) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWEmbedded",
        "HOTSPOT_FAULT pid=%d tid=%d signum=%d handled=1 downstream=%d",
        getpid(), gettid(), SIGBUS, downstream);
  }
  return valid ? 0 : EPROTO;
}

int host_carrier_fault(struct session *p, JNIEnv *env, int number,
                       int (*command)(enum request)) {
  const struct probe *probe = NULL;
  for (size_t i = 0; i < sizeof probes / sizeof *probes; i++) {
    if (probes[i].number == number) {
      probe = &probes[i];
      break;
    }
  }
  if (!probe) {
    return EINVAL;
  }

  jclass mapped = NULL;
  if (number == SIGBUS) {
    mapped = (*env)->FindClass(env, "probe/MappedFileFault");
    jmethodID prime =
        mapped ? (*env)->GetStaticMethodID(env, mapped, "prime", "()I") : NULL;
    if (!prime || (*env)->CallStaticIntMethod(env, mapped, prime) != 0x5a ||
        (*env)->ExceptionCheck(env)) {
      return EPROTO;
    }
  }

  long page = sysconf(_SC_PAGESIZE);
  struct carrier_fault_sample *sample = &p->carrier_fault;
#if defined(__aarch64__)
  if (number == SIGFPE) {
    int supported;
    int error = floating_trap_probe(&supported);
    if (error) {
      return error;
    }
    if (!supported) {
      probe = &floating_control;
      sample->injected = 1;
    }
  }
#endif
  sample->number = number;
  sample->code = probe->code;
  int error = page <= 0 ? EINVAL : map_fault(sample, (size_t)page);
  if (error) {
    return error;
  }

  error = command(CARRIER_FAULT_OPEN);
  if (error) {
    if (sample->address && error != EOWNERDEAD) {
      munmap(sample->address, (size_t)page);
    }
    return error;
  }

  struct downstream *route = &routes[number];
  route->probe = probe;
  uint64_t before[4] = {0}, during[4] = {0};
  struct sigaction before_user, after_user;
  const char *stage = "read VM and kernel actions";
  error = kernel_action(number, before);
  if (!error && sigaction(number, NULL, &before_user)) {
    error = errno;
  }
  if (!error) {
    stage = "exercise Host and Guest";
    atomic_store_explicit(&route->active, 1, memory_order_release);
    if (number == SIGSYS) {
      error = enable_syscall_probe(sample->pc, (uintptr_t)probe->pc);
    }
    if (!error) {
#if defined(__aarch64__)
      error = number == SIGFPE && !sample->injected
                  ? exercise_floating(p, route)
                  : exercise(p, route);
#else
      error = exercise(p, route);
#endif
    }
    if (!error && mapped) {
      stage = "check HotSpot mapped file fault";
      error = check_hotspot_mapping(env, mapped, route);
    }
    atomic_store_explicit(&route->active, 0, memory_order_release);
  }
  if (!error) {
    stage = "verify unchanged VM and kernel actions";
    error = kernel_action(number, during);
    if (!error && (memcmp(before, during, sizeof before) ||
                   sigaction(number, NULL, &after_user) ||
                   before_user.sa_sigaction != after_user.sa_sigaction ||
                   before_user.sa_flags != after_user.sa_flags ||
                   memcmp(&before_user.sa_mask, &after_user.sa_mask,
                          sizeof before_user.sa_mask))) {
      error = EPROTO;
    }
  }

  if (error == EOWNERDEAD) {
    return error;
  }
  int close_error = command(CARRIER_FAULT_CLOSE);
  if (close_error != EOWNERDEAD && sample->address) {
    munmap(sample->address, (size_t)page);
  }
  if (error) {
    __android_log_print(
        ANDROID_LOG_ERROR, "GWEmbedded",
        "fault signum=%d stage=%s error=%d guest=%d host=%d external=%d "
        "kernel_before=%lx kernel_during=%lx previous=%lx",
        number, stage, error, atomic_load(&sample->handled),
        atomic_load(&route->host), atomic_load(&route->external),
        (unsigned long)before[0], (unsigned long)during[0],
        (unsigned long)route->action.sa_sigaction);
  }
  return close_error == EOWNERDEAD || !error ? close_error : error;
}
