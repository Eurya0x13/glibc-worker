#define _GNU_SOURCE
#include "snappy-signal.h"
#include "runtime_bridge.h"

#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static struct sigaction previous;
static uintptr_t art_entry;
static timer_t timer;
static int token;
static uintptr_t first, last;
static _Atomic unsigned packets, in_image, in_loop, hits, errors;
static _Atomic uintptr_t last_pc, last_guest, last_host, last_saved;

static uintptr_t kernel_entry(void) {
  uintptr_t action[4] = {0};
  return syscall(SYS_rt_sigaction, SIGSEGV, NULL, action, sizeof(uint64_t))
             ? 0
             : action[0];
}

static uintptr_t read_platform(void) {
  uintptr_t platform;
  __asm__ volatile("mov %0, x18" : "=r"(platform));
  return platform;
}

static void sample(int number, siginfo_t *packet, void *opaque) {
  uintptr_t platform = read_platform();
  if (number == SIGSEGV && packet->si_code == SI_TIMER &&
      packet->si_value.sival_ptr == &token) {
    ucontext_t *frame = opaque;
    uintptr_t guest = frame->uc_mcontext.regs[18];
    uintptr_t pc = frame->uc_mcontext.pc;
    atomic_fetch_add_explicit(&packets, 1, memory_order_relaxed);
    if (pc >= first - 0x16000 && pc < first - 0x16000 + 0x30f55) {
      atomic_fetch_add_explicit(&in_image, 1, memory_order_relaxed);
    }
    if (pc >= first && pc < last && guest < 65536) {
      atomic_fetch_add_explicit(&in_loop, 1, memory_order_relaxed);
      uintptr_t saved;
      if (gw_host_runtime_borrowed_signal_x18(&saved)) {
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
      } else if (platform != saved) {
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
      } else if (guest != saved) {
        atomic_fetch_add_explicit(&hits, 1, memory_order_relaxed);
        atomic_store_explicit(&last_pc, pc - (first - 0x16000),
                              memory_order_relaxed);
        atomic_store_explicit(&last_guest, guest, memory_order_relaxed);
        atomic_store_explicit(&last_host, platform, memory_order_relaxed);
        atomic_store_explicit(&last_saved, saved, memory_order_relaxed);
      }
    }
    return;
  }

  if (previous.sa_flags & SA_SIGINFO) {
    previous.sa_sigaction(number, packet, opaque);
  } else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN) {
    previous.sa_handler(number);
  } else if (previous.sa_handler == SIG_DFL) {
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigaction(number, &action, NULL);
  }
}

int snappy_signal_prepare(void) {
  art_entry = kernel_entry();
  Dl_info owner;
  if (!art_entry || !dladdr((void *)art_entry, &owner) || !owner.dli_fname ||
      !strstr(owner.dli_fname, "libsigchain.so")) {
    return ENOTSUP;
  }
  printf("Snappy kernel predecessor %s\n", owner.dli_fname);

  if (sigaction(SIGSEGV, NULL, &previous)) {
    return errno;
  }
  /* Consume only tagged test packets after ART. Untagged signals still reach
   * HotSpot with the same frame and under its original mask. */
  struct sigaction action = previous;
  action.sa_sigaction = sample;
  action.sa_flags |= SA_SIGINFO;
  if (sigaction(SIGSEGV, &action, NULL) || kernel_entry() != art_entry) {
    return EPROTO;
  }
  return 0;
}

int snappy_signal_sdk(bool active) {
  uintptr_t entry = kernel_entry();
  if (!active) {
    if (entry != art_entry) {
      return EPROTO;
    }
    printf("Snappy restored the ART kernel predecessor\n");
    return sigaction(SIGSEGV, &previous, NULL) ? errno : 0;
  }

  Dl_info owner;
  if (!entry || entry == art_entry || !dladdr((void *)entry, &owner) ||
      !owner.dli_fname || !strstr(owner.dli_fname, "libglibc_bridge.so")) {
    return EPROTO;
  }
  printf("Snappy kernel gateway %s\n", owner.dli_fname);
  return 0;
}

static uintptr_t snappy_base(void) {
  FILE *maps = fopen("/proc/self/maps", "re");
  if (!maps) {
    return 0;
  }
  uintptr_t base = 0;
  char line[4096];
  while (fgets(line, sizeof line, maps)) {
    unsigned long start, offset;
    if (strstr(line, "libtrial_snappy.so") &&
        sscanf(line, "%lx-%*lx %*s %lx", &start, &offset) == 2 && !offset) {
      base = start;
      break;
    }
  }
  fclose(maps);
  return base;
}

/* Both Snappy buffers start one byte into a direct allocation. Compare every
 * byte without interpreting unaligned ByteBuffer.equals in the signal loop. */
jboolean JNICALL snappy_matches(JNIEnv *env, jclass cls, jobject expected,
                               jobject actual, jint length) {
  (void)cls;
  if (length <= 0 || !expected || !actual ||
      (*env)->GetDirectBufferCapacity(env, expected) <= length ||
      (*env)->GetDirectBufferCapacity(env, actual) <= length) {
    return JNI_FALSE;
  }

  const unsigned char *left = (*env)->GetDirectBufferAddress(env, expected);
  const unsigned char *right = (*env)->GetDirectBufferAddress(env, actual);
  return left && right && memcmp(left + 1, right + 1, (size_t)length) == 0;
}

jint JNICALL snappy_signal(JNIEnv *env, jclass cls, jboolean start) {
  (void)env;
  (void)cls;
  if (!start) {
    if (timer_delete(timer)) {
      return -errno;
    }
    unsigned samples = atomic_load(&hits);
    unsigned failures = atomic_load(&errors);
    printf(
        "Snappy ART chain packets=%u in_image=%u in_loop=%u restored_x18=%u "
        "mismatches=%u pc=%#lx guest=%#lx host=%#lx expected=%#lx\n",
        atomic_load(&packets), atomic_load(&in_image), atomic_load(&in_loop),
        samples, failures, atomic_load(&last_pc), atomic_load(&last_guest),
        atomic_load(&last_host), atomic_load(&last_saved));
    return failures ? -EPROTO : (jint)samples;
  }

  uintptr_t base = snappy_base();
  if (!base) {
    return -ENOENT;
  }
  /* Pinned JAR's original compress loop. The SDK uses no DSO offsets. */
  first = base + 0x16000;
  last = base + 0x1605c;
  atomic_store(&hits, 0);
  atomic_store(&errors, 0);
  atomic_store(&packets, 0);
  atomic_store(&in_image, 0);
  atomic_store(&in_loop, 0);
  atomic_store(&last_pc, 0);
  atomic_store(&last_guest, 0);
  atomic_store(&last_host, 0);
  atomic_store(&last_saved, 0);
  struct sigevent event = {.sigev_notify = SIGEV_THREAD_ID,
                           .sigev_signo = SIGSEGV,
                           .sigev_notify_thread_id = gettid(),
                           .sigev_value.sival_ptr = &token};
  if (timer_create(CLOCK_MONOTONIC, &event, &timer)) {
    return -errno;
  }

  struct itimerspec tick = {.it_value.tv_nsec = 50000,
                            .it_interval.tv_nsec = 50000};
  if (timer_settime(timer, 0, &tick, NULL)) {
    int error = errno;
    timer_delete(timer);
    return -error;
  }
  return 0;
}
