#define _GNU_SOURCE
#include "nonlocal-state.h"
#include "signal-stack.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef void (*restore_fn)(void *, int);

#define GW_SCOPE_STATE offsetof(struct gw_nonlocal_scope, previous)

_Static_assert(offsetof(struct gw_nonlocal_scope, captures) ==
                   GW_SCOPE_STATE + 8,
               "checkpoint scope capture layout");
_Static_assert(offsetof(struct gw_nonlocal_scope, generation) ==
                   GW_SCOPE_STATE + 16,
               "checkpoint scope generation layout");
_Static_assert(offsetof(struct gw_nonlocal_scope, guarded) ==
                   GW_SCOPE_STATE + 24,
               "checkpoint scope guard layout");
_Static_assert(sizeof(struct gw_nonlocal_checkpoint) == 64,
               "checkpoint layout");
_Static_assert(sizeof(struct gw_nonlocal_transfer) == 72,
               "checkpoint transfer layout");

static void *captures[GW_CAPTURE_COUNT];
static restore_fn restores[4];
extern int gw_nonlocal_interposed(void) __attribute__((weak));
extern void signal_host_prune_notifications(void) __attribute__((weak));
extern void gw_guest_fd_lease_end(const void *) __attribute__((weak));
extern void gw_guest_fd_lease_unwind(uintptr_t, uintptr_t)
    __attribute__((weak));
extern void gw_guest_fd_lease_context(uintptr_t, uintptr_t, size_t)
    __attribute__((weak));
extern int signal_host_stack_bounds(uintptr_t *, size_t *)
    __attribute__((weak));
#ifndef __ANDROID__
static int (*native_setcontext)(const ucontext_t *);
extern uint64_t signal_host_logical_mask(uint64_t) __attribute__((weak));
extern uint64_t signal_host_physical_mask(uint64_t) __attribute__((weak));
#endif

static void prepare_native_restore(void) {
  /* Native mask restoration bypasses public sigprocmask. Retire invalidated
   * notification levels before it can unblock them at the target. */
  if (signal_host_prune_notifications) {
    signal_host_prune_notifications();
  }
}

int gw_nonlocal_ready(void) {
  return captures[0] && gw_nonlocal_interposed && gw_nonlocal_interposed();
}

int gw_nonlocal_init(void) {
  /* Bootstrap only, serialized before creating recipients. No resolution is
   * performed in a signal handler or while transferring a continuation. */
  if (captures[0]) {
    return 0;
  }
#ifdef __ANDROID__
  const char *save[] = {"sigsetjmp", "setjmp", "_setjmp"};
#else
  const char *save[] = {"__sigsetjmp", "setjmp", "_setjmp"};
#endif
#ifndef __ANDROID__
  native_setcontext = dlsym(RTLD_NEXT, "setcontext");
  captures[GW_CONTEXT_CAPTURE] = dlsym(RTLD_NEXT, "getcontext");
  captures[GW_SWAP_CAPTURE] = dlsym(RTLD_NEXT, "swapcontext");
  if (!native_setcontext || !captures[GW_CONTEXT_CAPTURE] ||
      !captures[GW_SWAP_CAPTURE]) {
    return ENOSYS;
  }
#endif
  const char *jump[] = {"siglongjmp", "longjmp", "_longjmp"};
  void *resolved[6];
  for (unsigned i = 0; i < 3; ++i) {
    resolved[i] = dlsym(RTLD_NEXT, save[i]);
    resolved[i + 3] = dlsym(RTLD_NEXT, jump[i]);
    if (!resolved[i] || !resolved[i + 3]) {
      return ENOSYS;
    }
  }
#ifdef __GLIBC__
  /* Fortified callers redirect all longjmp spellings to this entry. Keep
   * libc's stack validity checks on the final restore rather than bypassing
   * them with the unchecked entry.
   * https://github.com/bminor/glibc/blob/glibc-2.41/setjmp/bits/setjmp2.h
   */
  restore_fn checked = (restore_fn)dlsym(RTLD_NEXT, "__longjmp_chk");
  if (!checked) {
    return ENOSYS;
  }
  restores[3] = checked;
#endif
  for (unsigned i = 0; i < 3; ++i) {
    restores[i] = (restore_fn)resolved[i + 3];
    captures[i] = resolved[i];
  }
  return 0;
}

void *gw_nonlocal_capture(void *buffer, unsigned kind, uintptr_t sp,
                          uintptr_t pc) {
  if (kind >= GW_CAPTURE_COUNT || !captures[kind]) {
    _exit(125);
  }

  /* Never interpret or replace the libc's saved caller or pointer protection.
   * https://github.com/bminor/glibc/blob/glibc-2.41/sysdeps/x86_64/setjmp.S
   * https://android.googlesource.com/platform/bionic/+/main/libc/arch-arm64/bionic/setjmp.S
   */
  int saved = errno;
  uint64_t mask = gw_nonlocal_mask_block();
  gw_nonlocal_state_capture(buffer, kind, sp, pc, GW_SCOPE_STATE);
  gw_nonlocal_mask_restore(mask);
  errno = saved;
  return captures[kind];
}

void gw_nonlocal_enter(struct gw_nonlocal_scope *scope) {
  uint64_t mask = gw_nonlocal_mask_block();
  gw_nonlocal_state_enter(scope, GW_SCOPE_STATE);
  gw_nonlocal_mask_restore(mask);
}

int gw_nonlocal_pending(void) {
  return gw_nonlocal_state_pending();
}

int gw_nonlocal_finish_thread(void) {
  int saved = errno;
  uint64_t mask = gw_nonlocal_mask_block();
  int error = gw_nonlocal_state_finish();

  gw_nonlocal_mask_restore(mask);
  errno = saved;
  return error;
}

void gw_nonlocal_suspend_transfer(struct gw_nonlocal_transfer *saved) {
  gw_nonlocal_state_suspend(saved);
}

void gw_nonlocal_restore_transfer(const struct gw_nonlocal_transfer *saved) {
  gw_nonlocal_state_restore(saved);
}

const void *gw_nonlocal_scope_current(void) {
  return gw_nonlocal_state_current();
}

int gw_nonlocal_select(struct gw_nonlocal_scope *from,
                       struct gw_nonlocal_scope *to) {
  return gw_nonlocal_state_select(from, to, GW_SCOPE_STATE);
}

static void retire_jumped_descriptors(uintptr_t sp) {
  if (sp && gw_guest_fd_lease_unwind) {
    uintptr_t low;
    size_t size;
    uintptr_t top =
        signal_host_stack_bounds && signal_host_stack_bounds(&low, &size)
            ? low + size
            : 0;
    gw_guest_fd_lease_unwind(sp, top);
  }
}

static _Noreturn void continue_transfer(void) {
  struct gw_nonlocal_transfer transfer;
  if (gw_nonlocal_state_take(&transfer, GW_SCOPE_STATE)) {
    prepare_native_restore();
    if (transfer.kind == GW_NONLOCAL_RESUME) {
      transfer.resume(transfer.buffer);
      _exit(125);
    }
    if (transfer.kind == GW_NONLOCAL_ROUTE) {
      /* The receiver cleans up with signals blocked, just like intermediate
       * landing scopes. Its caller owns restoration of the execution mask. */
      restores[0](transfer.target->landing, 1);
      __builtin_unreachable();
    }
    retire_jumped_descriptors(transfer.jump_sp);
    gw_nonlocal_mask_restore(transfer.mask);
    transfer.restore(transfer.buffer, transfer.value);
  } else {
    struct gw_nonlocal_scope *top = gw_nonlocal_state_current();
    if (top) {
      restores[0](top->landing, 1);
    }
  }
  _exit(125);
}

void gw_nonlocal_leave(struct gw_nonlocal_scope *scope) {
  uint64_t mask = gw_nonlocal_mask_block();
  if (gw_nonlocal_state_current() != scope) {
    _exit(125);
  }
  if (gw_guest_fd_lease_end) {
    gw_guest_fd_lease_end(scope);
  }
  gw_nonlocal_state_leave(scope, GW_SCOPE_STATE);
  if (gw_nonlocal_pending()) {
    continue_transfer();
  }
  gw_nonlocal_mask_restore(mask);
}

static _Noreturn void transfer(const struct gw_nonlocal_checkpoint *record,
                               void *buffer, int value, restore_fn restore,
                               uint64_t mask) {
  const struct gw_nonlocal_transfer request = {
      .kind = GW_NONLOCAL_RESTORE,
      .buffer = buffer,
      .value = value,
      .restore = restore,
      .target = record->scope,
      .target_generation = record->generation,
      .mask = mask,
      .jump_sp = record->kind == GW_CONTEXT_CAPTURE ? 0 : record->sp};
  gw_nonlocal_state_restore(&request);
  continue_transfer();
}

_Noreturn void gw_nonlocal_jump(void *buffer, int value, unsigned kind) {
  if (kind >= 4 || !restores[kind]) {
    _exit(125);
  }
  uint64_t mask = gw_nonlocal_mask_block();
  struct gw_nonlocal_scope *top = gw_nonlocal_state_current();
  const struct gw_nonlocal_checkpoint *r = gw_nonlocal_state_lookup(buffer);
  if (!top ||
      (r && r->kind != GW_CONTEXT_CAPTURE && r->scope == top &&
       r->generation == top->generation && r->guarded == top->guarded)) {
    retire_jumped_descriptors(r ? r->sp : 0);
    prepare_native_restore();
    gw_nonlocal_mask_restore(mask);
    restores[kind](buffer, value);
    __builtin_unreachable();
  }
  /* An unobserved capture cannot establish which live resources it skips.
   * This remains an integration failure, never a compatibility success. */
  if (!r || r->kind == GW_CONTEXT_CAPTURE || gw_nonlocal_pending() ||
      !gw_nonlocal_state_live(r, GW_SCOPE_STATE)) {
    _exit(125);
  }
  transfer(r, buffer, value, restores[kind], mask);
}

#ifndef __ANDROID__
struct host_context_copy {
  ucontext_t value;
#if defined(__x86_64__)
  struct _libc_fpstate fp;
#endif
};

static int restore_context(ucontext_t *context, uint64_t mask) {
  /* Saved makecontext stacks can still be resumed. Limit lease retirement to
   * a known stack containing the destination and the waiter. */
  uintptr_t low, sp = gw_signal_interrupted_sp(context);
  size_t size;
  if (gw_guest_fd_lease_context && signal_host_stack_bounds &&
      signal_host_stack_bounds(&low, &size) && sp - low < size) {
    gw_guest_fd_lease_context(sp, low, size);
  }
  prepare_native_restore();
  if (signal_host_logical_mask && signal_host_physical_mask) {
    uint64_t saved;
    memcpy(&saved, &context->uc_sigmask, sizeof saved);
    saved = signal_host_physical_mask(signal_host_logical_mask(saved));
    memcpy(&context->uc_sigmask, &saved, sizeof saved);
  }
  int result = native_setcontext(context);
  int error = errno;
  gw_nonlocal_mask_restore(mask);
  errno = error;
  return result;
}

static void finish_context_transfer(void *buffer, int unused) {
  (void)unused;
  struct host_context_copy restored = *(struct host_context_copy *)buffer;
  if (syscall(SYS_munmap, buffer, sizeof restored)) {
    _exit(125);
  }
#if defined(__x86_64__)
  if (restored.value.uc_mcontext.fpregs) {
    restored.value.uc_mcontext.fpregs = &restored.fp;
  }
#endif
  restore_context(&restored.value, UINT64_MAX);
  _exit(125);
}

int gw_nonlocal_setcontext(const ucontext_t *context) {
  if (!native_setcontext) {
    errno = ENOSYS;
    return -1;
  }
  uint64_t mask = gw_nonlocal_mask_block();
  struct gw_nonlocal_scope *top = gw_nonlocal_state_current();
  const struct gw_nonlocal_checkpoint *record =
      top ? gw_nonlocal_state_context(
                context, gw_signal_interrupted_sp(context),
                gw_signal_interrupted_pc(context), GW_SCOPE_STATE)
          : NULL;
  if (!top || (record && record->scope == top &&
               gw_nonlocal_state_live(record, GW_SCOPE_STATE))) {
    ucontext_t direct = *context;
    return restore_context(&direct, mask);
  }
  if (!record || gw_nonlocal_pending() ||
      !gw_nonlocal_state_live(record, GW_SCOPE_STATE)) {
    gw_nonlocal_mask_restore(mask);
    errno = ENOTSUP;
    return -1;
  }

  struct host_context_copy *copy =
      (void *)syscall(SYS_mmap, NULL, sizeof *copy, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (copy == MAP_FAILED) {
    int error = errno;
    gw_nonlocal_mask_restore(mask);
    errno = error;
    return -1;
  }
  copy->value = *context;
#if defined(__x86_64__)
  if (context->uc_mcontext.fpregs) {
    copy->fp = *context->uc_mcontext.fpregs;
  }
#endif
  transfer(record, copy, 0, finish_context_transfer, UINT64_MAX);
}

#endif

static uint64_t begin_route(struct gw_nonlocal_scope *target) {
  uint64_t mask = gw_nonlocal_mask_block();
  if (!target || !gw_nonlocal_state_reachable(target, GW_SCOPE_STATE) ||
      !target->generation || gw_nonlocal_pending() || !gw_nonlocal_ready()) {
    _exit(125);
  }
  return mask;
}

_Noreturn void gw_nonlocal_route(struct gw_nonlocal_scope *target) {
  uint64_t mask = begin_route(target);
  if (target->guarded) {
    _exit(125);
  }
  const struct gw_nonlocal_transfer request = {
      .kind = GW_NONLOCAL_ROUTE,
      .target = target,
      .target_generation = target->generation,
      .mask = mask};
  gw_nonlocal_state_restore(&request);
  continue_transfer();
}

_Noreturn void gw_nonlocal_retire_to(struct gw_nonlocal_scope *target,
                                     void (*resume)(void *), void *argument) {
  uint64_t mask = begin_route(target);
  const struct gw_nonlocal_transfer request = {
      .kind = GW_NONLOCAL_RESUME,
      .target = target,
      .target_generation = target->generation,
      .resume = resume,
      .buffer = argument,
      .mask = mask};
  gw_nonlocal_state_restore(&request);
  continue_transfer();
}
