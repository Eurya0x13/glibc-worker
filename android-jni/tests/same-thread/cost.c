#define _GNU_SOURCE
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>

#include "domain_context.h"
#include "full_protocol.h"
#if defined(__ANDROID__) && defined(__aarch64__)
#include "borrowed-platform.h"
#define BORROWED_PLATFORM 1
#else
#define BORROWED_PLATFORM 0
#endif

enum test {
  DIRECT,
  TRANSITION,
#if BORROWED_PLATFORM
  BORROWED_TRANSITION,
#endif
  FRAME_ONLY,
  FRAME_DEEP,
  PACK_EXACT,
  PACK_FULL,
  CALLBACK,
  REENTRY,
  FUTEX,
  MUTEX,
  CONDITION,
  TEST_COUNT
};

static const char *const names[] = {
    [DIRECT] = "direct",
    [TRANSITION] = "transition",
#if BORROWED_PLATFORM
    [BORROWED_TRANSITION] = "borrowed_transition",
#endif
    [FRAME_ONLY] = "frame",
    [FRAME_DEEP] = "frame_deep",
    [PACK_EXACT] = "pack_exact",
    [PACK_FULL] = "pack_full",
    [CALLBACK] = "callback",
    [REENTRY] = "reentry",
    [FUTEX] = "futex",
    [MUTEX] = "mutex",
    [CONDITION] = "condition",
};

static struct {
  struct domain host, guest;
  struct fb_context frames;
  struct fb_event request_event, response_event;
  _Atomic uint32_t request, response;
  _Atomic int done;
  uint32_t input, output, callback_result;
  int depth;
  enum test mode;
} state;

static pthread_mutex_t task_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t task_ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t task_done = PTHREAD_COND_INITIALIZER;
#if GW_RPC_PROFILE
_Thread_local struct gw_rpc_row *gw_rpc_current;
_Thread_local struct gw_rpc_scope *gw_rpc_scope_current;
static struct gw_rpc_row event_rows[2];

static void report_events(const char *thread, const struct gw_rpc_row *row) {
  struct gw_rpc_counters costs = {0};
  gw_rpc_accumulate(&costs, row);
  fprintf(stderr,
          "events thread=%s waits=%" PRIu64 " success=%" PRIu64
          " eagain=%" PRIu64 " eintr=%" PRIu64 " wakes=%" PRIu64
          " woken=%" PRIu64 " errors=%" PRIu64 "\n",
          thread, costs.wait_syscalls, costs.wait_success, costs.wait_eagain,
          costs.wait_eintr, costs.wake_syscalls, costs.wake_threads,
          costs.syscall_errors);
}
#endif
#if BORROWED_PLATFORM
static struct gw_borrowed_host_stack carrier;
#endif
static _Alignas(16) unsigned char guest_stack[65536];

extern void domain_start(void);

__attribute__((noinline)) static uint32_t leaf(uint32_t value) {
  return value + UINT32_C(1);
}

static void yield_to_host(void) {
  domain_swap(&state.guest, &state.host);
}

/* This stack stays suspended across the synchronous callback. Nested entry
 * yields back to the nested Host continuation before resuming the outer call.
 */
static void serve_guest(void *unused) {
  (void)unused;
  for (;;) {
    if (state.mode == CALLBACK || state.mode == REENTRY) {
      yield_to_host();
      if (state.mode == REENTRY) {
        state.callback_result = leaf(state.input);
        yield_to_host();
      }

      state.output = state.callback_result;
    } else {
      state.output = leaf(state.input);
    }

    yield_to_host();
  }
}

static void init_guest(void) {
  uintptr_t sp = (uintptr_t)(guest_stack + sizeof guest_stack);
  state.guest = (struct domain){.sp = sp,
                                .tp = (uintptr_t)__builtin_thread_pointer(),
                                .pc = (uintptr_t)domain_start};
#if defined(__aarch64__)
  state.guest.saved[1] = (uintptr_t)serve_guest;
  __asm__ volatile("mov %0, x18" : "=r"(state.guest.saved[12]));
  __asm__ volatile("mrs %0, fpcr" : "=r"(state.guest.saved[21]));
  __asm__ volatile("mrs %0, fpsr" : "=r"(state.guest.saved[22]));
#elif defined(__x86_64__)
  state.guest.saved[3] = (uintptr_t)serve_guest;
  __asm__ volatile("stmxcsr %0" : "=m"(state.guest.saved[6]));
  __asm__ volatile("fnstcw %0" : "=m"(state.guest.saved[7]));
#endif
}

static void enter_guest(void) {
#if BORROWED_PLATFORM
  if (state.mode == BORROWED_TRANSITION || state.mode == CALLBACK ||
      state.mode == REENTRY) {
    gw_borrowed_platform_swap(&state.host, &state.guest, &carrier);
    return;
  }
#endif
  domain_swap(&state.host, &state.guest);
}

__attribute__((noinline)) static uint32_t run_transition(uint32_t value) {
  state.input = value;
  enter_guest();
  if (state.mode == CALLBACK || state.mode == REENTRY) {
    if (state.mode == REENTRY) {
      enter_guest();
    } else {
      state.callback_result = leaf(value);
    }
    enter_guest();
  }

  return state.output;
}

__attribute__((noinline)) static void service_frame(struct fb_call *call) {
  /* Keep the published argument packet observable even in this local
   * consumer, which needs only the first argument for its checksum. */
  __asm__ volatile("" : : "r"(call) : "memory");
  int request = atomic_load_explicit(&call->request, memory_order_acquire);
  call->result.i = (jint)leaf((uint32_t)call->args[0].i);
  atomic_store_explicit(&call->response, request, memory_order_release);
}

__attribute__((noinline)) static uint32_t run_frame(uint32_t value) {
  assert(fb_ensure_frame(&state.frames, state.depth + 1));
  struct fb_call *call = fb_call_at(&state.frames, state.depth++);
  int request = gw_rpc_next_sequence(
      atomic_load_explicit(&call->request, memory_order_relaxed));

  call->error = 0;
  call->result = (jvalue){0};
  call->diagnostic[0] = '\0';
  call->sig[0] = '\0';
  if (state.mode == FRAME_ONLY || state.mode == FRAME_DEEP) {
    call->args[0].i = (jint)value;
  } else {
    jvalue args[FB_ARGS + 2];
    size_t count = 4;
    if (state.mode == PACK_FULL) {
      memset(args, 0, sizeof args);
      count = FB_ARGS + 2;
    }

    args[0] = (jvalue){.i = (jint)value};
    args[1] = (jvalue){.d = (double)value};
    args[2] = (jvalue){.j = (jlong)value};
    args[3] = (jvalue){.l = (jobject)&state.frames};
    memcpy(call->args, args, count * sizeof *args);
  }

  atomic_store_explicit(&call->request, request, memory_order_release);
  service_frame(call);
  assert(atomic_load_explicit(&call->response, memory_order_acquire) ==
         request);
  state.depth--;
  return (uint32_t)call->result.i;
}

static void *futex_peer(void *unused) {
  (void)unused;
  assert(!prctl(PR_SET_NAME, "gw-futex-peer", 0, 0, 0));
#if GW_RPC_PROFILE
  gw_rpc_current = &event_rows[1];
#endif
  uint32_t previous = 0;
  for (;;) {
    uint32_t event = fb_event_sample(&state.request_event);
    uint32_t request =
        atomic_load_explicit(&state.request, memory_order_acquire);
    if (atomic_load_explicit(&state.done, memory_order_acquire)) {
      return NULL;
    }

    if (request != previous) {
      previous = request;
      atomic_store_explicit(&state.response, leaf(request),
                            memory_order_release);
      fb_event_notify(&state.response_event);
    } else {
      fb_event_wait(&state.request_event, event);
    }
  }
}

__attribute__((noinline)) static uint32_t run_futex(uint32_t value) {
  atomic_store_explicit(&state.request, value, memory_order_release);
  fb_event_notify(&state.request_event);
  for (;;) {
    uint32_t event = fb_event_sample(&state.response_event);
    uint32_t result =
        atomic_load_explicit(&state.response, memory_order_acquire);
    if (result == value + 1) {
      return result;
    }

    fb_event_wait(&state.response_event, event);
  }
}

static void *condition_peer(void *unused) {
  (void)unused;
  assert(!prctl(PR_SET_NAME, "gw-cond-peer", 0, 0, 0));
  uint32_t previous = 0;
  assert(!pthread_mutex_lock(&task_lock));
  while (!atomic_load_explicit(&state.done, memory_order_relaxed)) {
    uint32_t request =
        atomic_load_explicit(&state.request, memory_order_relaxed);
    if (request == previous) {
      assert(!pthread_cond_wait(&task_ready, &task_lock));
      continue;
    }

    previous = request;
    state.output = leaf(request);
    assert(!pthread_cond_signal(&task_done));
  }
  assert(!pthread_mutex_unlock(&task_lock));
  return NULL;
}

__attribute__((noinline)) static uint32_t run_condition(uint32_t value) {
  assert(!pthread_mutex_lock(&task_lock));
  atomic_store_explicit(&state.request, value, memory_order_relaxed);
  assert(!pthread_cond_signal(&task_ready));
  while (state.output != value + 1) {
    assert(!pthread_cond_wait(&task_done, &task_lock));
  }
  uint32_t result = state.output;
  assert(!pthread_mutex_unlock(&task_lock));
  return result;
}

__attribute__((noinline)) static uint32_t run_mutex(uint32_t value) {
  assert(!pthread_mutex_lock(&task_lock));
  uint32_t result = leaf(value);
  assert(!pthread_mutex_unlock(&task_lock));
  return result;
}

static uint64_t clock_ns(clockid_t clock) {
  struct timespec now;
  assert(clock_gettime(clock, &now) == 0);
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void measure(unsigned batch, uint32_t iterations, uint32_t *next) {
  uint32_t (*run)(uint32_t) = run_transition;
  if (state.mode == DIRECT) {
    run = leaf;
  } else if (state.mode >= FRAME_ONLY && state.mode <= PACK_FULL) {
    run = run_frame;
  } else if (state.mode == FUTEX) {
    run = run_futex;
  } else if (state.mode == MUTEX) {
    run = run_mutex;
  } else if (state.mode == CONDITION) {
    run = run_condition;
  }

  struct rusage before, after;
  assert(getrusage(RUSAGE_THREAD, &before) == 0);
  uint64_t start = clock_ns(CLOCK_MONOTONIC);
  uint64_t cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID);
  uint64_t sum = 0;
  for (uint32_t i = 0; i < iterations; ++i) {
    sum += run(*next + i);
  }
  cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
  uint64_t elapsed = clock_ns(CLOCK_MONOTONIC) - start;
  assert(getrusage(RUSAGE_THREAD, &after) == 0);

  uint64_t expected =
      (uint64_t)iterations * (2 * (uint64_t)*next + iterations + 1) / 2;
  assert(sum == expected);
  *next += iterations;
  if (batch) {
    printf("%s,%u,%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%ld,%ld,%" PRIu64 "\n",
           names[state.mode], batch, iterations, elapsed, cpu,
           after.ru_nvcsw - before.ru_nvcsw, after.ru_nivcsw - before.ru_nivcsw,
           sum);
  }
}

static void run_series(enum test mode, unsigned batches, uint32_t iterations) {
  state.mode = mode;
  if (mode == FUTEX || mode == CONDITION) {
    const char *name = mode == FUTEX ? "gw-futex-caller" : "gw-cond-caller";
    assert(!prctl(PR_SET_NAME, name, 0, 0, 0));
  }
  state.depth = mode == FRAME_DEEP ? FB_DEPTH : 0;
  state.output = 0;
  atomic_store_explicit(&state.request, 0, memory_order_relaxed);
  atomic_store_explicit(&state.done, 0, memory_order_relaxed);

  if (mode == FRAME_DEEP) {
    uint64_t start = clock_ns(CLOCK_MONOTONIC);
    assert(fb_ensure_frame(&state.frames, state.depth + 1));
    uint64_t elapsed = clock_ns(CLOCK_MONOTONIC) - start;
    fprintf(stderr, "frame_growth_ns=%" PRIu64 " capacity=%d\n", elapsed,
            fb_frame_capacity(&state.frames));
  }

  /* Stack setup and thread creation are outside the measurement windows. */
  init_guest();
  pthread_t peer;
  if (mode == FUTEX) {
#if GW_RPC_PROFILE
    gw_rpc_current = &event_rows[0];
#endif
    assert(pthread_create(&peer, NULL, futex_peer, NULL) == 0);
  } else if (mode == CONDITION) {
    assert(!pthread_create(&peer, NULL, condition_peer, NULL));
  }

  uint32_t next = 1;
  measure(0, iterations, &next);
  for (unsigned i = 1; i <= batches; ++i) {
    measure(i, iterations, &next);
  }

  if (mode == FUTEX) {
    atomic_store_explicit(&state.done, 1, memory_order_release);
    fb_event_notify(&state.request_event);
    assert(pthread_join(peer, NULL) == 0);
#if GW_RPC_PROFILE
    report_events("caller", &event_rows[0]);
    report_events("peer", &event_rows[1]);
    gw_rpc_current = NULL;
#endif
  } else if (mode == CONDITION) {
    assert(!pthread_mutex_lock(&task_lock));
    atomic_store_explicit(&state.done, 1, memory_order_relaxed);
    assert(!pthread_cond_signal(&task_ready));
    assert(!pthread_mutex_unlock(&task_lock));
    assert(!pthread_join(peer, NULL));
  }
}

int main(int argc, char **argv) {
  if (argc != 4) {
    fprintf(stderr, "Usage: %s MODE BATCHES ITERATIONS\n", argv[0]);
    return 2;
  }

  enum test selected = DIRECT;
  while (selected < TEST_COUNT && strcmp(argv[1], names[selected]) != 0) {
    ++selected;
  }
  int all = strcmp(argv[1], "all") == 0;
  char *batch_end, *iteration_end;
  unsigned long batches = strtoul(argv[2], &batch_end, 10);
  unsigned long iterations = strtoul(argv[3], &iteration_end, 10);
  if ((!all && selected == TEST_COUNT) || *batch_end || *iteration_end ||
      !batches || batches > 1000 || !iterations || iterations > 1000000) {
    fprintf(stderr, "Invalid mode, batch count or iteration count\n");
    return 2;
  }

#if BORROWED_PLATFORM
  assert(gw_borrowed_platform_install() == 0);
  assert(gw_borrowed_platform_stack(&carrier) == 0);
#endif
  puts(
      "mode,batch,iterations,wall_ns,caller_cpu_ns,voluntary,involuntary,"
      "checksum");
  if (all) {
    for (enum test mode = DIRECT; mode < TEST_COUNT; ++mode) {
      run_series(mode, (unsigned)batches, (uint32_t)iterations);
    }
  } else {
    run_series(selected, (unsigned)batches, (uint32_t)iterations);
  }
#if BORROWED_PLATFORM
  gw_borrowed_platform_release(&carrier);
  assert(gw_borrowed_platform_restore() == 0);
#endif
}
