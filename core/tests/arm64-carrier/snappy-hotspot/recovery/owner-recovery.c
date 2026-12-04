#define _GNU_SOURCE
#include "../../snappy-art/session.h"
#include "owner-recovery.h"
#include "nonlocal-mask.h"
#include "signal-stack.h"
#include <dlfcn.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>

enum transfer_kind { JUMP = 1, CHECKED_JUMP, CONTEXT };

struct stack_range {
  uintptr_t low;
  size_t size;
};

struct target {
  void *address;
  struct recovery_scope *owner;
  const ucontext_t *link;
  uintptr_t pc, sp;
  struct stack_range stack;
  int context, prepared;
};

struct target_page {
  struct target_page *previous;
  unsigned used;
  struct target records[48];
};

struct recovery_scope {
  struct recovery_scope *parent, *detached_owner;
  struct target_page *pages;
  sigjmp_buf escape;
  struct stack_range detached;
  ucontext_t *return_context;
};

static _Atomic uintptr_t carrier;
static struct recovery_scope *current;
static void *arming;
static struct stack_range native_stack;

static struct {
  struct recovery_scope *owner;
  void *address;
  int value, kind;
} pending;

static gw_libc_context_hook context_policy;
static int (*in_guest_handler)(void);
static void (*checked_jump)(void *, int);

static int own_carrier(void) {
  return atomic_load_explicit(&carrier, memory_order_acquire) ==
         (uintptr_t)__builtin_thread_pointer();
}

static struct target *find(const void *address, int context) {
  for (struct recovery_scope *scope = current; scope; scope = scope->parent) {
    for (struct target_page *page = scope->pages; page; page = page->previous) {
      for (unsigned i = 0; i < page->used; ++i) {
        if (page->records[i].address == address &&
            page->records[i].context == context) {
          return &page->records[i];
        }
      }
    }
  }
  return NULL;
}

static int contains(struct stack_range range, uintptr_t value) {
  return value - range.low < range.size;
}

static void set_carrier_stack(uintptr_t low, size_t size) {
  native_stack = (struct stack_range){low, size};
}

static int on_detached_stack(void) {
  char here;
  return own_carrier() && current &&
         contains(current->detached, (uintptr_t)&here);
}

static void capture(void *address, int context, int prepared) {
  uint64_t mask = gw_nonlocal_mask_block();
  struct target *record = find(address, context);
  struct recovery_scope *owner = current;
  const ucontext_t *saved = context ? address : NULL;
  int detached = saved && !prepared &&
                 contains(current->detached, gw_signal_interrupted_sp(saved));
  /* Re-saving an already parked outer frame must update the outer record.
   * A new buffer first seen in the nested call still retires with that call. */
  if (detached && record && record->owner == current->detached_owner &&
      record->stack.low == current->detached.low &&
      record->stack.size == current->detached.size) {
    owner = record->owner;
  }

  if (!record || record->owner != owner) {
    struct target_page *page = owner->pages;
    if (!page || page->used == sizeof page->records / sizeof *page->records) {
      page = mmap(NULL, sizeof *page, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (page == MAP_FAILED) {
        _exit(125);
      }
      page->previous = owner->pages;
      owner->pages = page;
    }
    record = &page->records[page->used++];
  }

  *record = (struct target){.address = address,
                            .owner = owner,
                            .context = context,
                            .prepared = prepared};
  if (saved) {
    record->pc = gw_signal_interrupted_pc(saved);
    record->sp = gw_signal_interrupted_sp(saved);
    if (prepared) {
      record->link = saved->uc_link;
      record->stack = (struct stack_range){(uintptr_t)saved->uc_stack.ss_sp,
                                           saved->uc_stack.ss_size};
    } else if (detached) {
      record->stack = current->detached;
      record->link = owner->return_context;
    }
  }
  gw_nonlocal_mask_restore(mask);
}

static _Noreturn void escape(void) {
  siglongjmp(current->escape, 1);
}

static void route(void *address, int kind, int value) {
  const struct target *target = find(address, kind == CONTEXT);
  if (target && target->owner == current) {
    return;
  }

  if (!target || pending.owner || on_detached_stack()) {
    _exit(125);
  }

  pending.owner = target->owner;
  pending.address = address;
  pending.kind = kind;
  pending.value = value;
  escape();
}

static void jump_event(void *buffer, int value, int restore) {
  if (!own_carrier() || !current || buffer == (void *)current->escape ||
      buffer == arming) {
    return;
  }
  if (in_guest_handler && in_guest_handler()) {
    if (restore && find(buffer, 0)) {
      _exit(125);
    }
    return;
  }
  if (restore && on_detached_stack()) {
    _exit(125);
  }

  if (restore) {
    route(buffer, restore == 2 ? CHECKED_JUMP : JUMP, value);
  } else {
    capture(buffer, 0, 0);
  }
}

static int same_target(const struct target *record, const ucontext_t *value) {
  return record && record->pc == gw_signal_interrupted_pc(value) &&
         record->sp == gw_signal_interrupted_sp(value);
}

static int preflight_swap(const struct target *record, ucontext_t *saved,
                          const ucontext_t *target) {
  if (saved == target || pending.owner) {
    return EXDEV;
  }
  if (on_detached_stack()) {
    return target == current->return_context ? 0 : EXDEV;
  }
  if (record->owner == current && !record->stack.size) {
    return 0;
  }

  /* Crossing live Java activations is allowed only into an independent
   * Guest stack with the incoming JNI frame as its explicit return target. */
  struct stack_range stack = record->stack;
  /* AArch64 makecontext starts at the aligned end of an empty descending
   * stack. Only a constructed entry may use that one-past address. */
  if (!native_stack.size || !stack.size ||
      UINTPTR_MAX - stack.low < stack.size ||
      contains(native_stack, stack.low) || contains(stack, native_stack.low) ||
      (!contains(stack, record->sp) &&
       !(record->prepared && record->sp == stack.low + stack.size))) {
    return EXDEV;
  }
  if (record->prepared) {
    if (saved != record->link || target->uc_link != record->link ||
        (uintptr_t)target->uc_stack.ss_sp != stack.low ||
        target->uc_stack.ss_size != stack.size) {
      return EXDEV;
    }
  } else if (record->link != record->owner->return_context ||
             (record->owner == current && record->link != saved) ||
             stack.low != record->owner->detached.low ||
             stack.size != record->owner->detached.size) {
    return EXDEV;
  }

  current->return_context = saved;
  current->detached = stack;
  current->detached_owner = record->prepared ? current : record->owner;
  return 0;
}

static int context_event(enum gw_context_operation operation, ucontext_t *saved,
                         const ucontext_t *target, const uint64_t *entry_mask) {
  int error =
      context_policy ? context_policy(operation, saved, target, entry_mask) : 0;
  if (error || !own_carrier() || !current ||
      (in_guest_handler && in_guest_handler())) {
    return error;
  }

  if (operation == GW_CONTEXT_CAPTURE || operation == GW_CONTEXT_CONSTRUCT) {
    capture(saved, 1, operation == GW_CONTEXT_CONSTRUCT);
    return 0;
  }

  const struct target *record = find(target, 1);
  if (!same_target(record, target)) {
    return EXDEV;
  }
  if (operation == GW_CONTEXT_SWAP) {
    return preflight_swap(record, saved, target);
  }
  if (operation == GW_CONTEXT_RESTORE) {
    /* ARM64 finishes swapcontext through setcontext. A detached function's
     * uc_link may also return through this hook while its Java frames live. */
    if (on_detached_stack()) {
      return target == current->return_context ? 0 : EXDEV;
    }
    if (record->stack.size) {
      return current->return_context &&
                     record->stack.low == current->detached.low &&
                     record->stack.size == current->detached.size
                 ? 0
                 : EXDEV;
    }
    route((void *)target, CONTEXT, 0);
  }
  return 0;
}

static int run_entry(struct recovery_scope *scope, int (*entry)(void *),
                     void *argument) {
  arming = scope->escape;
  if (sigsetjmp(scope->escape, 1)) {
    return RECOVERY_REQUESTED;
  }
  arming = NULL;

  current = scope;
  return entry(argument);
}

static int call(int (*entry)(void *), void *argument) {
  uint64_t carrier_mask;
  if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &carrier_mask,
              sizeof carrier_mask)) {
    return errno;
  }

  int nested = own_carrier();
  if (!nested) {
    uintptr_t expected = 0;
    if (!atomic_compare_exchange_strong(
            &carrier, &expected, (uintptr_t)__builtin_thread_pointer())) {
      return EBUSY;
    }
  }

  struct recovery_scope scope = {.parent = current};
  int result = run_entry(&scope, entry, argument);
  current = scope.parent;
  while (scope.pages) {
    struct target_page *page = scope.pages;
    scope.pages = page->previous;
    munmap(page, sizeof *page);
  }
  if (!nested) {
    pending.owner = NULL;
    atomic_store_explicit(&carrier, 0, memory_order_release);
  }
  if (result == RECOVERY_REQUESTED) {
    /* The libc context hook can escape from its blocked critical section.
     * The GNU jump restores the logical mask. Release the physical mask
     * on the landing, after unlinking the abandoned recovery scope. */
    gw_nonlocal_mask_restore(carrier_mask);
  }
  return result;
}

static int resume(void) {
  if (!own_carrier() || !current || !pending.owner) {
    return EPROTO;
  }
  if (pending.owner != current) {
    escape();
  }

  void *address = pending.address;
  int kind = pending.kind;
  int value = pending.value;
  pending.owner = NULL;
  if (kind == CONTEXT) {
    return setcontext(address) == -1 ? errno : EPROTO;
  }
  if (kind == CHECKED_JUMP) {
    checked_jump(address, value);
    _exit(125);
  }
  siglongjmp(address, value);
}

static void cancel(void) {
  if (own_carrier()) {
    pending.owner = NULL;
  }
}

int embedded_recovery_prepare(struct recovery_endpoint *endpoint,
                              const char *image, gw_libc_context_hook policy,
                              int (*handling)(void)) {
  int (*jump)(void (*)(void *, int, int)) =
      dlsym(RTLD_DEFAULT, "__gw_domain_jump_hook");
  int (*context)(unsigned, gw_libc_context_hook) =
      dlsym(RTLD_DEFAULT, "__gw_domain_context_hook");
  checked_jump = dlsym(RTLD_DEFAULT, "__longjmp_chk");
  if (!jump || !context || !checked_jump) {
    return ENOTSUP;
  }

  void *module = dlopen(image, RTLD_LOCAL | RTLD_NOW);
  if (!module) {
    return ENOEXEC;
  }
  void *outer = dlsym(module, "Java_probe_snappy_RecoveryWindow_runNative");
  void *inner = dlsym(module, "Java_probe_snappy_RecoveryWindow_request");
  if (!outer || !inner) {
    dlclose(module);
    return ENOEXEC;
  }

  /* These hooks remain installed for the process lifetime. The signal frame
   * policy has priority over any target registered by a JNI callback. */
  context_policy = policy;
  in_guest_handler = handling;
  if (jump(jump_event) || context(3, context_event)) {
    dlclose(module);
    return ENOTSUP;
  }

  *endpoint = (struct recovery_endpoint){.call = call,
                                         .resume = resume,
                                         .cancel = cancel,
                                         .set_carrier_stack = set_carrier_stack,
                                         .on_detached_stack = on_detached_stack,
                                         .image = module,
                                         .outer = outer,
                                         .inner = inner};
  return 0;
}

int embedded_recovery_finish(struct recovery_endpoint *endpoint) {
  if (!endpoint->image) {
    return 0;
  }
  if (atomic_load_explicit(&carrier, memory_order_acquire)) {
    return EBUSY;
  }
  if (dlclose(endpoint->image)) {
    return EPROTO;
  }
  *endpoint = (struct recovery_endpoint){0};
  return 0;
}
