#pragma once
/* Private, versioned transport shared by the matching Host and GNU service.
 * Public callers configure the runtime through runtime_bridge.h. */
#include "domain.h"
#include "signal-execution.h"
#include "full_bridge.h"
#include "borrowed_carrier.h"
#include "bootstrap_wire.h"
#include "direct_callout.h"
#include <stdatomic.h>
#include <string.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ucontext.h>

#define GW_DOMAIN_NOTE_OWNER "GWC"
#define GW_DOMAIN_NOTE_TYPE UINT32_C(0x47574401)
#define GW_DOMAIN_LIBC_CAPABILITIES UINT64_C(0x4757440100000012)
#define GW_DOMAIN_CAP_ADOPTION UINT64_C(1)
#define GW_DOMAIN_CAP_NATIVE_UNWIND UINT64_C(2)
#define GW_DOMAIN_CAP_STOP_QUIESCENT UINT64_C(4)
#define GW_DOMAIN_CAP_WORKER_ASYNC UINT64_C(8)
#define GW_DOMAIN_CAP_ADOPTED_ASYNC UINT64_C(16)
#define GW_DOMAIN_CAP_BORROWED UINT64_C(32)
#define GW_DOMAIN_CAP_BORROWED_CONCURRENT UINT64_C(64)
#define GW_DOMAIN_ELF_UNCERTAIN (-1000)
#define GW_DOMAIN_OWNER_NAME "gw-guest-owner"
#define GW_DOMAIN_STOP_MASK \
  (UINT64_MAX &             \
   ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1))))

enum {
  JNI_DOMAIN_ALLOC = 1,
  JNI_DOMAIN_FREE,
  JNI_DOMAIN_STOP,
  JNI_DOMAIN_CHECK_STOP,
  JNI_DOMAIN_LOOKUP
};

struct jni_domain_signal;

struct jni_domain_context {
  struct exchange exchange;
  void *token;
  _Atomic int stop, ready;
  int id;
  int fail_allocate;
  void *abort_checkpoint;
  struct fb_call *abort_call;
  void (*abort_entry)(void *);
  uintptr_t abort_stack;
  uint64_t guest_mask;
  int guest_native_active;
  int executing_guest;
  stack_t guest_altstack;
  /* Opaque, owning-domain addresses. Only the owner dereferences them. */
  void *host_rpc;
  const void *host_guard;
  void *jump_record;
  void *jump_target;
  struct jni_domain_signal *jump_signal_target;
  uint64_t jump_host_mask;
  int jump_value, jump_resume, jump_kind;
  void *guest_rpc_owner;
  int abort_resume;
  ucontext_t *parked_guest;
  int resume_parked;
  struct jni_domain_signal *guest_signal;
  struct jni_domain_signal *live_signals;
  struct gw_borrowed_carrier borrowed;
  struct jni_domain_context *borrowed_next;
  int borrowed_retirement;
  uintptr_t borrowed_physical;
  int borrowed_stop_error;
#ifndef GW_DOMAIN_NONLOCAL
  /* Same OS thread on both stacks. The receiver takes and clears the frame
     before invoking code that can reenter the other stack. */
  struct fb_call *pending_call;
  struct fb_rpc *pending_rpc;
  struct fb_context *direct_context;
  int pending_rpc_direct;
  JNIEnv *guest_env;
  const void *vm_callout; /* ARM64 VM-handle leaf calls only */
  void *vm_active_context; /* Cleared on the carrier before GNU TLS teardown. */
  int *guest_depth;
  uint64_t *guest_module;
  void (*guest_execute_direct)(struct fb_call *);
  const void *guest_entries; /* Immutable GNU targets, never a second JNIEnv. */
#endif
};

struct jni_domain_signal {
  struct jni_domain_context *carrier;
  struct jni_domain_signal *previous;
  struct jni_domain_signal *live_next;
  struct gw_signal_execution *execution;
  const ucontext_t *continuation;
  uintptr_t continuation_sp;
  ucontext_t *frame;
  uintptr_t stack_floor;
  void *mapping;
  size_t mapping_size;
  uint64_t initial_mask;
  uint64_t carrier_mask, previous_carrier_mask;
  int previous_active, pinned, kernel_frame;
};

struct jni_domain_session {
  struct full_bridge *bridge;

  union {
    struct jni_domain_context *context;
    struct fb_call *lookup;
  };

  _Atomic int request, response;
  int operation, error;
  _Atomic uint64_t borrowed_tls_epoch;
  int guest_notification;
  uint64_t reserved_signals;
  uint64_t guest_virtual_signals;
  void (*entry)(void *);
  void (*note_guest)(int, long, uintptr_t);
  void (*guest_thread)(int);
  int (*bind_guest_kernel)(void (*)(int, void *, void *),
                           struct gw_signal_target *(*)(void));
  int (*quarantine_signals)(void); /* TLS-free, callable from Guest. */
  struct gw_signal_execution_entries signal_entries;
  struct gw_guest_fd_state *guest_fds;
  uintptr_t signal_cookie;
  size_t signal_page_size;
  int (*signal_invoke)(void *);
  void (*signal_finish)(void *, enum gw_signal_exit);
  int (*signal_resume)(int, void *, void *);
  int (*signal_call)(const struct domain_signal_call *);
  int (*signal_select_host)(int, void *, void *);
  int (*signal_prepare_retire)(int, void *, void *);
  const struct gw_host_callout_table *callout;
  /* Published with STOP response, after the native kernel mask is installed.
   * The supervisor never resumes application work or unmasks after this ACK. */
  uint64_t owner_start_mask, owner_stopped_mask;
};

static inline struct gw_jni_wire_layout gw_jni_transport_layout(void) {
#if defined(__x86_64__) && !defined(__ANDROID__)
  _Static_assert(offsetof(ucontext_t, uc_stack) == 16 &&
                     offsetof(ucontext_t, uc_mcontext) == 40 &&
                     offsetof(mcontext_t, gregs) == 0 &&
                     offsetof(mcontext_t, fpregs) == 184 &&
                     sizeof(mcontext_t) == 256 &&
                     offsetof(struct _libc_fpstate, cwd) == 0 &&
                     offsetof(struct _libc_fpstate, mxcsr) == 24 &&
                     offsetof(ucontext_t, uc_sigmask) == 296,
                 "Linux x86-64 signal frame prefix");
  const uint32_t architecture = GW_JNI_ARCH_X86_64;
#elif defined(__aarch64__)
  const uint32_t architecture = GW_JNI_ARCH_AARCH64;
#else
#error Unsupported JNI transport architecture
#endif
  uint32_t features = 0;
#if GW_RPC_PROFILE
  features |= GW_JNI_BOOT_PROFILE;
#endif
#if GW_FUTEX_WAKE_FILTER
  features |= GW_JNI_BOOT_WAKE_FILTER;
#endif
#ifdef GW_DOMAIN_NONLOCAL
  features |= GW_JNI_BOOT_NATIVE_UNWIND;
#endif

  return (struct gw_jni_wire_layout){
      .architecture = architecture,
      .features = features,
      .session = sizeof(struct jni_domain_session),
      .bridge_offset = offsetof(struct jni_domain_session, bridge),
      .context = sizeof(struct jni_domain_context),
      .exchange = sizeof(struct exchange),
      .bridge = sizeof(struct full_bridge),
      .carrier = sizeof(struct fb_context),
      .rpc = sizeof(struct fb_rpc),
      .call = sizeof(struct fb_call),
      .contexts = FB_CONTEXTS,
      .frames = FB_DEPTH,
      .modules = FB_MODULES,
      .page_items = FB_PAGE_ITEMS,
      .siginfo = sizeof(siginfo_t),
      .ucontext = sizeof(ucontext_t),
      .sigmask = offsetof(ucontext_t, uc_sigmask),
      .mcontext = offsetof(ucontext_t, uc_mcontext)};
}

static inline void wake_word(_Atomic int *p) {
  syscall(SYS_futex, p, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

static inline void wait_word(_Atomic int *p, int v) {
  syscall(SYS_futex, p, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0);
}
