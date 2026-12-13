#define _GNU_SOURCE
#include "domain_transport.h"
#include "direct_handoff.h"
#include "elf_executor.h"
#include "tls_lease.h"
#include "guest_internal.h"
#include "nonlocal-mask.h"
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#include <sys/prctl.h>
#ifdef GW_DOMAIN_NONLOCAL
#include "domain_unwind.h"
#include "guest-signal-dispatch.h"
#include "domain_signal_workers.h"
#include "domain_jump.h"
#include "signal-stack.h"
#endif

#ifndef GW_JNI_BORROWED_SERVICE
static const struct {
  Elf64_Nhdr header;
  char owner[4];
  Elf64_Word transport;
} service_note __attribute__((used, section(".note.gw.domain"), aligned(4))) = {
    .header = {.n_namesz = 4,
               .n_descsz = sizeof(Elf64_Word),
               .n_type = GW_DOMAIN_NOTE_TYPE},
    .owner = GW_DOMAIN_NOTE_OWNER,
    .transport = GW_JNI_BOOTSTRAP_VERSION};
#endif

static struct jni_domain_session *session;
static __thread struct jni_domain_context *current;
static _Thread_local int owner_thread;
static pthread_mutex_t elf_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gw_elf_mailbox elf_mailbox;

#ifdef GW_JNI_BORROWED_SERVICE
static struct jni_domain_context *borrowed_contexts;
static int elf_uncertain;
static uint64_t (*carrier_ticket)(void *);

static int validate_carrier_tls(const struct jni_domain_context *c) {
  if (!c->borrowed.token || !carrier_ticket) {
    return EPROTO;
  }

  return gw_tls_match_lease(c->borrowed_physical, c->exchange.guest.tp,
                            c->borrowed.ticket,
                            carrier_ticket(c->borrowed.token))
             ? 0
             : EPROTO;
}

static int validate_tls_refresh(const struct fb_call *command) {
  uint64_t epoch =
      atomic_load_explicit(&session->borrowed_tls_epoch, memory_order_acquire);
  if (!gw_tls_match_epoch(epoch, command->tls_epoch)) {
    return EPROTO;
  }

  /* The writer's epoch proves admission is closed to other carriers.
     The submitting carrier is parked in the synchronous owner mailbox. */
  for (const struct jni_domain_context *c = borrowed_contexts; c;
       c = c->borrowed_next) {
    int error = validate_carrier_tls(c);
    if (error) {
      return error;
    }
  }
  return 0;
}

static int publish_carrier_tls(void) {
  if (!borrowed_contexts) {
    return 0;
  }

  struct gw_borrowed_tls_snapshot tls = {0};
  int error = gw_borrowed_tls_collect(&tls);
  for (struct jni_domain_context *c = borrowed_contexts; !error && c;
       c = c->borrowed_next) {
    error = gw_borrowed_tls_apply(&tls, &c->borrowed, c->borrowed_physical, 1);
  }
  gw_borrowed_tls_dispose(&tls);
  return error;
}

static void run_elf_operation(struct fb_call *cmd) {
  int changes_tls = fb_mutates_guest_tls(cmd->op);
  if (!elf_uncertain && changes_tls) {
    elf_uncertain = validate_tls_refresh(cmd);
  }
  if (!elf_uncertain) {
    fg_elf_operation(cmd);
    if (changes_tls) {
      elf_uncertain = publish_carrier_tls();
    }
  }
  if (elf_uncertain) {
    cmd->error = GW_DOMAIN_ELF_UNCERTAIN;
    snprintf(cmd->diagnostic, sizeof cmd->diagnostic,
             "Cannot prove borrowed Guest TLS refresh (%d)", elf_uncertain);
  }
}

static int allocate_borrowed_context(struct jni_domain_context *c) {
  c->borrowed_physical = c->exchange.guest.tp;
  int error = gw_borrowed_carrier_admit(&c->borrowed, c->borrowed_physical,
                                        c->exchange.host_tid, NULL, 0, 262144);
  if (error) {
    return error;
  }

  if (validate_carrier_tls(c) ||
      gw_borrowed_carrier_refresh(&c->borrowed, c->borrowed_physical)) {
    return EOWNERDEAD;
  }

  c->exchange.guest.sp = c->exchange.stack_high & ~(uintptr_t)15;
  c->borrowed_next = borrowed_contexts;
  borrowed_contexts = c;
  return 0;
}

static int free_context(struct jni_domain_context *c) {
  struct jni_domain_context **link = &borrowed_contexts;
  while (*link && *link != c) {
    link = &(*link)->borrowed_next;
  }
  if (!*link) {
    return ESRCH;
  }

  int error = gw_borrowed_carrier_release(&c->borrowed);
  if (!error) {
    *link = c->borrowed_next;
  }
  return error;
}

#else
static void run_elf_operation(struct fb_call *cmd) {
  fg_elf_operation(cmd);
}
#endif

static void lock_elf_mailbox(void) {
  pthread_mutex_lock(&elf_lock);
}

static void unlock_elf_mailbox(void) {
  pthread_mutex_unlock(&elf_lock);
}

static void notify_elf_owner(void) {
  fb_event_notify(&fb_context_at(G, 0)->guest_event);
}

static const struct gw_elf_executor_ops elf_ops = {
    .lock = lock_elf_mailbox,
    .unlock = unlock_elf_mailbox,
    .notify_owner = notify_elf_owner,
    .park = wait_word,
    .wake = wake_word,
    .execute = run_elf_operation,
};

void gw_guest_elf_operation(struct fb_call *cmd) {
  int source = owner_thread ? GW_ELF_OWNER
               : current    ? GW_ELF_CARRIER
                            : GW_ELF_GUEST_PTHREAD;
  gw_elf_submit(&elf_mailbox, source, cmd, &elf_ops);
}

static int (*install_thread_hook)(void (*)(int));
static int (*allocate_domain)(void *, size_t, void **, void **, void **);
static int (*bind_domain)(void *);
static int (*run_domain)(void (*)(void *), void *);
static int (*finish_domain)(void);
static int (*free_domain)(void *);
static int (*reserve_signals)(uint64_t);

static int allocate_context(struct jni_domain_context *context) {
  if (context->fail_allocate) {
    return ENOMEM;
  }
#if GW_RPC_PROFILE
  int profile_error = fg_profile_prepare(fb_context_at(G, context->id));
  if (profile_error) {
    return profile_error;
  }
#endif

#ifdef GW_JNI_BORROWED_SERVICE
  return allocate_borrowed_context(context);
#else
  struct exchange *exchange = &context->exchange;
  void *tp, *top;
  int error = allocate_domain((void *)exchange->stack_low,
                              exchange->stack_high - exchange->stack_low,
                              &context->token, &tp, &top);
  if (!error) {
    exchange->guest.tp = (uintptr_t)tp;
    exchange->guest.sp = (uintptr_t)top & ~(uintptr_t)15;
  }
  return error;
#endif
}

#ifdef GW_DOMAIN_NONLOCAL
static int (*bind_mask)(uint64_t *, const uint64_t *, const int *, uint64_t);
static int (*install_sigaction_hook)(int (*)(int, const void *, void *, int *));
static int (*install_jump_hook)(void (*)(void *, int, int));
static int (*install_context_hook)(unsigned, gw_libc_context_hook);

static uint64_t virtual_signals(void) {
  return session->guest_notification ? gw_guest_virtual_mask()
                                     : session->reserved_signals;
}

static uint64_t logical_mask(uint64_t physical) {
  uint64_t virtual = virtual_signals();
  return (physical & ~virtual) | (current->guest_mask & virtual);
}

static uint64_t physical_mask(uint64_t logical) {
  uint64_t virtual = virtual_signals();
  return (logical & ~virtual) |
         (current->exchange.guest_execution_mask & virtual);
}
#endif

#ifdef GW_DOMAIN_NONLOCAL
uint64_t gw_domain_execution_mask(void) {
  return physical_mask(current->guest_mask);
}

uint64_t gw_domain_reserved_signals(void) {
  return virtual_signals();
}

static int signal_call_host(struct gw_signal_execution *source,
                            int (*entry)(int, void *, void *), void *argument,
                            void *context) {
  struct domain_signal_call call = {.entry = entry,
                                    .tp = source->host.tp,
                                    .info = argument,
                                    .context = context};
  struct gw_domain_controls controls;
  gw_domain_get_controls(&source->host, &controls);
  call.x18 = controls.platform;
  call.control[0] = controls.fp[0];
  call.control[1] = controls.fp[1];
  return session->signal_call(&call);
}

static void select_signal(struct jni_domain_signal *from,
                          struct jni_domain_signal *to) {
  if (gw_guest_signal_select(from->execution, to->execution)) {
    _exit(125);
  }
  current->guest_signal = to;
  current->exchange.guest_execution_mask = to->carrier_mask;
}

void gw_domain_signal_select(struct jni_domain_signal *source,
                             struct jni_domain_signal *target) {
  if (signal_call_host(source->execution, session->signal_select_host,
                       source->execution, target->execution)) {
    _exit(125);
  }
  select_signal(source, target);
}

void gw_domain_signal_retire_leaf(struct jni_domain_signal *source,
                                  struct jni_domain_signal *leaf) {
  struct jni_domain_signal *parent = leaf->previous;
  struct gw_signal_retirement plan = {.source = source->execution,
                                      .leaf = leaf->execution,
                                      .parent = parent->execution};
  if (signal_call_host(plan.source, session->signal_prepare_retire, &plan,
                       NULL)) {
    _exit(125);
  }

  select_signal(source, leaf);
  plan.source->swap(&plan.source->guest, &plan.leaf->host);

  /* The leaf's stack and records have been released by this point. */
  if (current->guest_signal != parent) {
    _exit(125);
  }
  if (parent != source) {
    select_signal(parent, source);
  }
}

uint64_t gw_domain_rpc_return_mask(uint64_t original) {
  return current->guest_native_active ? physical_mask(current->guest_mask)
                                      : original;
}

int gw_domain_native_enter(void) {
  int previous = current->guest_native_active;
  current->guest_native_active = 1;
  return previous;
}

void gw_domain_native_leave(int previous, int completed) {
  uint64_t mask = gw_nonlocal_mask_block();
  gw_signal_stack_get(&current->guest_altstack);
  if (completed) {
    current->guest_mask = logical_mask(mask);
  }
  current->guest_native_active = previous;
}

static void abort_native(void *argument) {
  struct jni_domain_context *c = argument;
  gw_signal_stack_set(&c->guest_altstack);
  struct gw_domain_native_checkpoint *frame = c->abort_checkpoint;
  sigjmp_buf *checkpoint = frame->buffer;
  siglongjmp(*checkpoint, 1);
}

static int guest_fault(int number, void *info, void *context) {
  if (session->guest_notification) {
    return gw_guest_workers_fault(number, info, context);
  }
  if (!current) {
    /* Genuine GNU pthreads use their native mask, stack, errno and TCB. They
     * have no suspended Host frame and therefore no Host logical mask. */
    uint64_t logical;
    memcpy(&logical, &((ucontext_t *)context)->uc_sigmask, sizeof logical);
    return gw_guest_signal_dispatch(
        number, info, context,
        (struct gw_guest_signal_state){.logical = &logical});
  }
  struct gw_guest_signal_state state = {
      .logical = &current->guest_mask,
      .carrier = current->exchange.guest_execution_mask,
      .virtual_mask = session->reserved_signals};
  return gw_guest_signal_dispatch(number, info, context, state);
}

static void guest_kernel_entry(int number, void *info, void *context) {
  if (number == session->guest_notification) {
    gw_guest_workers_notify(info, context);
    return;
  }
  if (guest_fault(number, info, context)) {
    _exit(126);
  }
}

static void suspend_for_host(struct jni_domain_context *c) {
  ucontext_t parked = {0};
  volatile sig_atomic_t resumed = 0;
  c->parked_guest = &parked;
  if (getcontext(&parked)) {
    _exit(125);
  }
  if (resumed) {
    return;
  }

  resumed = 1;
  parked.uc_stack = c->guest_altstack;
  c->exchange.swap(&c->exchange.guest, &c->exchange.host);
  c->parked_guest = NULL;
  if (c->resume_parked) {
    c->resume_parked = 0;
    /* Resume this owning GNU context with delivery masked. The logical
     * signal-mask edits have already been committed to the Guest recipient. */
    sigfillset(&parked.uc_sigmask);
    gw_domain_restore_context(&parked);
  }
}
#endif

int gw_domain_guest_active(void) {
  return current != NULL;
}

static void yield_host(void) {
  struct exchange *e = &current->exchange;
#ifdef GW_DOMAIN_NONLOCAL
  gw_nonlocal_mask_block();
  gw_signal_stack_get(&current->guest_altstack);
  if (session->guest_notification) {
    suspend_for_host(current);
  } else
#endif
  {
    e->swap(&e->guest, &e->host);
  }
#ifdef GW_DOMAIN_NONLOCAL
  gw_signal_stack_set(&current->guest_altstack);
#endif
}

static void execute_host_command(void) {
#ifdef GW_DOMAIN_NONLOCAL
  fg_pump();
#elif GW_DIRECT_HANDOFF
  struct fb_call *call = current->pending_call;
  if (!call) {
    _exit(125);
  }
  current->pending_call = NULL;
  fg_execute_direct(call);
#else
  struct fb_call *call = current->pending_call;
  if (!call) {
    _exit(125);
  }
  current->pending_call = NULL;
  fg_execute(call);
#endif
}

#if GW_DIRECT_HANDOFF
struct fb_context *gw_domain_direct_context(void) {
  return current ? current->direct_context : NULL;
}

const struct gw_host_callout_table *gw_domain_direct_callout(
    struct jni_domain_context **out_ctx) {
  if (!current || !session || !session->callout) {
    return NULL;
  }
  *out_ctx = current;
  return session->callout;
}

int gw_domain_direct_yield(struct fb_rpc *rpc) {
  if (!current || current->pending_rpc) {
    _exit(125);
  }
  current->pending_rpc = rpc;
  current->pending_rpc_direct = 1;
  yield_host();
  return current->pending_call != NULL;
}

/* Switch adapters report whether a nested call was passed on this stack. */
int gw_domain_direct_resume(void) {
  execute_host_command();
  yield_host();
  return current->pending_call != NULL;
}
#endif

int gw_domain_rpc(struct fb_rpc *rpc, int sequence, uint64_t execution_mask) {
#ifndef GW_DOMAIN_NONLOCAL
  (void)execution_mask;
#endif
  if (!gw_domain_guest_active()) {
    return 0;
  }
#ifndef GW_DOMAIN_NONLOCAL
  if (current->pending_rpc) {
    _exit(125);
  }
  current->pending_rpc = rpc;
  yield_host();
  while (atomic_load_explicit(&rpc->response, memory_order_acquire) !=
         sequence) {
    /* The Host entered a nested command while serving this RPC. Return its
       completion to that command, then resume waiting for the outer reply. */
    execute_host_command();
    yield_host();
  }
#else
  int active = current->guest_native_active;
  void *previous_rpc_owner = current->guest_rpc_owner;
  current->guest_rpc_owner = current->abort_checkpoint;
  if (active) {
    current->guest_mask = logical_mask(execution_mask);
  }
  while (atomic_load_explicit(&rpc->response, memory_order_acquire) !=
         sequence) {
    current->guest_native_active = 0;
    yield_host();
    execute_host_command(); /* Java may have re-entered a deeper native call. */
    current->guest_native_active = active;
  }
  current->guest_rpc_owner = previous_rpc_owner;
#endif
  return 1;
}

static void serve(void *argument) {
  struct jni_domain_context *c = argument;
  struct fb_context *w = fb_context_at(G, c->id);
#if GW_RPC_PROFILE
  int profile_error = fg_profile_enter(w);
  if (profile_error) {
    atomic_store_explicit(&c->ready, -profile_error, memory_order_release);
    return;
  }
#endif

  current = c;
#ifdef GW_DOMAIN_NONLOCAL
  c->abort_entry = abort_native;
  gw_domain_jump_bind(c);
  c->exchange.guest_signal = guest_fault;
  gw_signal_stack_set(&c->guest_altstack);
  int error =
      session->guest_notification
          ? gw_guest_signal_adopt(c)
          : bind_mask(&c->guest_mask, &c->exchange.guest_execution_mask,
                      &c->guest_native_active, session->reserved_signals);
  if (error) {
    _exit(126);
  }
#endif
  gid = c->id;
  gdepth = 0;
  gmodule = 0;
#if GW_DIRECT_HANDOFF
  c->direct_context = w;
#ifdef GW_JNI_BORROWED_SERVICE
  c->guest_entries = fg_guest_entries();
#else
  c->guest_env = &fg_env;
#endif
  c->guest_depth = &gdepth;
  c->guest_module = &gmodule;
  c->guest_execute_direct = fg_execute_direct;
  fg_env_box.dctx = c;
  fg_env_box.callout = session ? session->callout : NULL;
  fg_env_box.owner_tp = gw_guest_tp();
#endif
  w->guest_tid = (int)syscall(SYS_gettid);
  atomic_store_explicit(&c->ready, 1, memory_order_release);
  wake_word(&c->ready);
  yield_host();
  while (!atomic_load(&c->stop)) {
    execute_host_command();
    yield_host();
  }
#ifdef GW_DOMAIN_NONLOCAL
  if (session->guest_notification && gw_guest_signal_retire()) {
    _exit(126);
  }
  gw_domain_jump_finish();
#endif
#if GW_RPC_PROFILE
  fg_profile_leave();
#endif
#if GW_DIRECT_HANDOFF
  /* GNU TLS destructors still run on this stack before the Host withdraws
     the VM route. They must see the same inactive environment as fg_*. */
  c->vm_active_context = NULL;
  c->vm_callout = NULL;
  fg_env_box.callout = NULL;
  fg_env_box.dctx = NULL;
  fg_env_box.owner_tp = 0;
#endif
  gid = -1;
  current = NULL;
}

static void adopted_entry(void *argument) {
  struct jni_domain_context *c = argument;
#ifdef GW_JNI_BORROWED_SERVICE
  struct gw_borrowed_carrier *b = &c->borrowed;
  int error = b->enter(b->token, b->ticket);
  if (!error) {
    serve(c);
    error = b->leave(b->token, b->ticket);
  }
  if (!error) {
    error = gw_borrowed_carrier_retire(b);
  }
  c->borrowed_stop_error = error;
#else
  if (bind_domain(c->token) || run_domain(serve, c) || finish_domain()) {
    _exit(121);
  }
#endif
  c->exchange.state = DOMAIN_DONE;
  c->exchange.swap(&c->exchange.guest, &c->exchange.host);
  _exit(122);
}

static int resolve(void) {
#define API(variable, name)                          \
  do {                                               \
    *(void **)&variable = dlsym(RTLD_DEFAULT, name); \
    if (!variable) {                                 \
      return ELIBBAD;                                \
    }                                                \
  } while (0)
  unsigned long (*capabilities)(void);
  API(capabilities, "__gw_domain_capabilities");
  if (capabilities() != GW_DOMAIN_LIBC_CAPABILITIES) {
    return ELIBBAD;
  }
  API(install_thread_hook, "__gw_domain_thread_hook");
  API(allocate_domain, "__gw_domain_alloc");
  API(bind_domain, "__gw_domain_bind");
  API(run_domain, "__gw_domain_run");
  API(finish_domain, "__gw_domain_finish");
  API(free_domain, "__gw_domain_free");
  API(reserve_signals, "__gw_domain_reserve_signals");
#ifdef GW_DOMAIN_NONLOCAL
  API(bind_mask, "__gw_domain_mask_bind");
  API(install_sigaction_hook, "__gw_domain_sigaction_hook");
  API(install_jump_hook, "__gw_domain_jump_hook");
  API(install_context_hook, "__gw_domain_context_hook");
#endif
#undef API
  return 0;
}

static int quiesce_owner(void) {
  uint64_t all = UINT64_MAX, applied;
  if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all, NULL, sizeof all) ||
      syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &applied,
              sizeof applied)) {
    return errno;
  }
  if (applied != GW_DOMAIN_STOP_MASK) {
    return EIO;
  }
  if (session->note_guest) {
    session->note_guest(0, 0, 0);
  }
  session->owner_stopped_mask = applied;
  return 0;
}

static int stop_service(void) {
  int error = 0;
#ifdef GW_DOMAIN_NONLOCAL
  if (session->guest_notification) {
    error = gw_guest_workers_stop();
  }
#endif
  int stopped = quiesce_owner();
  return error ? error : stopped;
}

static _Noreturn void park_owner(void) {
  /* Do not resume full_guest_poll or invoke application code after STOP's
   * response. Host can stop its relay and restore its kernel handlers only
   * because this GNU thread can no longer receive catchable Host signals.
   * SIGKILL/SIGSTOP retain the kernel's process-wide semantics.
   * https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c
   * See sigprocmask(), including sigdelsetmask(SIGKILL/SIGSTOP).
   *
   * The root TCB, loader and stack remain process-pinned. pthread_exit here
   * could treat the GNU root as the last pthread and exit the Host process.
   * No automatic process exit or speculative reclamation belongs here. */
  int parked = 0;
  for (;;) {
    syscall(SYS_futex, &parked, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
  }
}

#ifdef GW_DOMAIN_NONLOCAL
static int setup_signals(void) {
  int helper = session->guest_notification;
  if (helper) {
    if (helper < SIGRTMIN || helper > SIGRTMAX) {
      return EINVAL;
    }
    int error = gw_guest_workers_start(helper, session->reserved_signals,
                                       session->owner_start_mask,
                                       session->quarantine_signals);
    if (error) {
      return error;
    }
    session->signal_cookie = gw_guest_signal_cookie();
    session->guest_fds = gw_guest_worker_fds();
    session->guest_virtual_signals = gw_guest_virtual_mask();
    gw_guest_signal_entries(&session->signal_entries);
    session->signal_invoke = gw_guest_signal_parked;
    session->signal_finish = gw_guest_signal_finish_parked;
    session->signal_resume = gw_domain_resume_signal;
  } else {
    gw_guest_signals_init(NULL, 0);
  }

  if (install_sigaction_hook(gw_guest_sigaction) ||
      !session->bind_guest_kernel ||
      session->bind_guest_kernel(guest_kernel_entry, gw_guest_worker_target)) {
    return EINVAL;
  }
  if (gw_domain_jump_init() || install_jump_hook(gw_domain_jump_event) ||
      install_context_hook(3, gw_domain_context_event)) {
    return EINVAL;
  }
  return 0;
}
#endif

#ifdef GW_JNI_BORROWED_SERVICE
int gw_borrowed_service_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
  if (argc != 2) {
    syscall(SYS_exit, 124);
    __builtin_unreachable();
  }
  struct gw_jni_bootstrap *boot =
      (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  owner_thread = 1;
#ifdef GW_JNI_BORROWED_SERVICE
  const unsigned kind = GW_JNI_SERVICE_BORROWED;
  const uint64_t borrowed =
      GW_DOMAIN_CAP_BORROWED | GW_DOMAIN_CAP_BORROWED_CONCURRENT;
#elif defined(GW_DOMAIN_NONLOCAL)
  const unsigned kind = GW_JNI_SERVICE_NATIVE_UNWIND;
#else
const unsigned kind = GW_JNI_SERVICE_ADOPTED;
#endif
  const uint64_t supported = gw_jni_boot_capabilities(kind);

  const struct gw_jni_wire_layout layout = gw_jni_transport_layout();
  const uint8_t identity[32] = {
#include "generated/bootstrap-identity.inc"
  };
  int startup_error = gw_jni_boot_validate(boot, &layout, &identity, supported);
  if (startup_error) {
    goto reject;
  }
#ifdef GW_JNI_BORROWED_SERVICE
  carrier_ticket = dlsym(RTLD_DEFAULT, "__gw_trial_ticket");
  if ((boot->required & borrowed) != borrowed || !carrier_ticket ||
      !dlsym(RTLD_DEFAULT, "__gw_trial_detach") ||
      !dlsym(RTLD_DEFAULT, "__gw_trial_discard") ||
      !dlsym(RTLD_DEFAULT, "__gw_trial_blocks")) {
    startup_error = ELIBBAD;
    goto reject;
  }
#endif
  session = (void *)(uintptr_t)boot->session_address;
  startup_error = resolve();
  if (startup_error) {
    goto reject;
  }
  if (syscall(SYS_prctl, PR_SET_NAME, GW_DOMAIN_OWNER_NAME, 0, 0, 0)) {
    startup_error = errno;
    goto reject;
  }
  if (session->guest_thread && install_thread_hook(session->guest_thread)) {
    startup_error = EINVAL;
    goto reject;
  }
  if (reserve_signals(session->reserved_signals)) {
    startup_error = EINVAL;
    goto reject;
  }
#ifdef GW_DOMAIN_NONLOCAL
  startup_error = setup_signals();
  if (startup_error) {
    goto reject;
  }
#endif
  startup_error = full_guest_start(session->bridge, boot->jni_version);
  if (startup_error) {
    goto reject;
  }
  if (session->note_guest) {
    session->note_guest(0, syscall(SYS_gettid),
                        (uintptr_t)__builtin_thread_pointer());
  }
#ifdef GW_DOMAIN_NONLOCAL
  if (session->guest_notification) {
    gw_guest_workers_unmask();
  } else {
    gw_nonlocal_mask_restore(session->owner_start_mask);
  }
#elif !defined(GW_JNI_BORROWED_SERVICE)
  gw_nonlocal_mask_restore(session->owner_start_mask);
#endif
  session->entry = adopted_entry;
  gw_jni_boot_complete(boot, 0, supported);
  wake_word(&boot->complete);
  int sequence = 0;
  for (;;) {
    struct fb_event *event = &fb_context_at(G, 0)->guest_event;
    unsigned observed = fb_event_sample(event);
    int request = atomic_load_explicit(&session->request, memory_order_acquire);
    if (request != sequence) {
      int operation = session->operation;
      session->error = 0;
      if (operation == JNI_DOMAIN_ALLOC) {
        session->error = allocate_context(session->context);
      } else if (operation == JNI_DOMAIN_FREE) {
        struct jni_domain_context *c = session->context;
#ifdef GW_JNI_BORROWED_SERVICE
        session->error = free_context(c);
#else
        session->error = free_domain(c->token);
#endif
#ifdef GW_JNI_BORROWED_SERVICE
      } else if (operation == JNI_DOMAIN_LOOKUP) {
        struct fb_call *lookup = session->lookup;
        if (lookup && lookup->op == FB_LOOKUP) {
          run_elf_operation(lookup);
        } else {
          session->error = EINVAL;
        }
#endif
#ifdef GW_DOMAIN_NONLOCAL
      } else if (operation == JNI_DOMAIN_CHECK_STOP) {
        session->error =
            session->guest_notification ? gw_guest_workers_check_stop() : 0;
#endif
      } else if (operation == JNI_DOMAIN_STOP) {
        session->error = stop_service();
      } else {
        session->error = EINVAL;
      }
      sequence = request;
      atomic_store_explicit(&session->response, sequence, memory_order_release);
      wake_word(&session->response);
      if (operation == JNI_DOMAIN_STOP) {
        park_owner();
      }
    }
    gw_elf_poll(&elf_mailbox, &elf_ops);
    full_guest_poll();
    fb_event_wait(event, observed);
  }
reject:
  gw_jni_boot_complete(boot, startup_error, 0);
  wake_word(&boot->complete);
  /* Host owns the session mapping, including after a failed handshake. */
  syscall(SYS_exit, 123);
  __builtin_unreachable();
}
