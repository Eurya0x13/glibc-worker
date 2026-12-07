/* Real Host command packing and loader transaction code; VM/Guest execution
   are test doubles. Failure cases run in separate child processes because
   production quarantine is irreversible. */
#define _GNU_SOURCE
#include <assert.h>
#include <limits.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "host_internal.h"
#include "bootstrap_wire.h"
#include "binding_store.h"
#include "dlopen_backend.h"
#include "domain_runtime.h"

/* The fake VM negotiates JNI 1.8; NDK's ART header omits this JRE constant. */
#ifndef JNI_VERSION_1_8
#define JNI_VERSION_1_8 0x00010008
#endif

static struct full_bridge bridge;
struct full_bridge *gw_host_bridge = &bridge;
jint gw_host_jni_version = JNI_VERSION_1_8;
static struct host_context context;
static int pending, pushed, popped, dropped, released, swept, fail_unregister;
static int fail_command, reject_load, throw_load, throw_prepare, throw_close;
static int hold_load_scope, fail_retire, rollback_attempts;
static int nested_load, throw_abort, discarded_abort_exception;
static uint64_t nested_module;
static int fail_check, fail_release, checked, hook_unbind_fail;
static uint64_t transaction_id;
static jint load_version = JNI_VERSION_1_8;
static int operations[32], operation_count, cleanup[32], cleanup_count;
static const char *exception_type;
static struct binding binding;
static int fail_pages;
static _Atomic int stall, published, returned;
static int monitor_fd, lose_reply;
static int complete_on_notify, host_polls, nested_callback;
static int borrowed_lookup, owner_lookups;
void *__real_mmap(void *, size_t, int, int, int, off_t);

/* Complete a fake Guest reply inside the real command's notification boundary.
   This deterministically exercises a response visible before the first poll;
   wall-clock sleeps cannot guarantee that interleaving. */
static void command_notify(struct fb_event *event);
#define fb_event_notify command_notify
#include "../../src/host/command.c"
#undef fb_event_notify

void *__wrap_mmap(void *p, size_t n, int prot, int flags, int fd, off_t off) {
  if (fail_pages) {
    errno = ENOMEM;
    return MAP_FAILED;
  }

  return __real_mmap(p, n, prot, flags, fd, off);
}

static jint push_frame(JNIEnv *env, jint capacity) {
  (void)env;
  (void)capacity;
  pushed++;
  return JNI_OK;
}

static jobject pop_frame(JNIEnv *env, jobject result) {
  (void)env;
  popped++;
  return result;
}

static jboolean exception_check(JNIEnv *env) {
  (void)env;
  return pending != 0;
}

static jthrowable exception_occurred(JNIEnv *env) {
  (void)env;
  return (jthrowable)(uintptr_t)pending;
}

static void exception_clear(JNIEnv *env) {
  (void)env;
  pending = 0;
}

static jint throw_exception(JNIEnv *env, jthrowable value) {
  (void)env;
  pending = (int)(uintptr_t)value;
  return JNI_OK;
}

static jclass find_class(JNIEnv *env, const char *name) {
  (void)env;
  exception_type = name;
  return (jclass)(uintptr_t)1;
}

static jint throw_new(JNIEnv *env, jclass cls, const char *message) {
  (void)env;
  (void)cls;
  (void)message;

  pending = 1;
  return JNI_OK;
}

static void delete_local(JNIEnv *env, jobject object) {
  (void)env;
  if (object == (jobject)(uintptr_t)43) {
    discarded_abort_exception++;
  }
}
#ifdef __ANDROID__
static const struct JNINativeInterface vm = {
#else
static const struct JNINativeInterface_ vm = {
#endif
    .PushLocalFrame = push_frame,
    .PopLocalFrame = pop_frame,
    .ExceptionCheck = exception_check,
    .ExceptionOccurred = exception_occurred,
    .ExceptionClear = exception_clear,
    .Throw = throw_exception,
    .FindClass = find_class,
    .ThrowNew = throw_new,
    .DeleteLocalRef = delete_local};
static JNIEnv environment = &vm;
__thread struct host_context *gw_host_current;

int gw_domain_borrowed(void) {
  return borrowed_lookup;
}

int gw_domain_call_begin(struct fb_context *context) {
  (void)context;
  assert(!borrowed_lookup);
  return 0;
}

void gw_domain_call_end(void) {}

uint64_t gw_domain_loader_epoch(void) {
  return 9;
}

int gw_domain_loader_begin(void) {
  assert(!borrowed_lookup);
  return 0;
}

int gw_domain_loader_wait(void) {
  assert(!borrowed_lookup);
  return 0;
}

void gw_domain_loader_end(void) {}

int gw_domain_release_context(void) {
  abort();
}

int gw_loader_on_retirement_thread(void) {
  return 0;
}

int gw_domain_host_active(void) {
  return 0;
}

int gw_domain_command_direct(struct host_context *c, struct fb_call *call) {
  (void)c;
  (void)call;
  abort();
}

int gw_domain_command(struct host_context *c, struct fb_call *call, int seq) {
  (void)c;
  (void)call;
  (void)seq;
  assert(!borrowed_lookup);
  return 0;
}

int gw_domain_owner_lookup(struct fb_call *lookup) {
  assert(borrowed_lookup && lookup->op == FB_LOOKUP && lookup->module == 17);
  owner_lookups++;
  if (!strcmp(lookup->sig, "symbol")) {
    lookup->result.j = 31;
    *(struct fb_code_origin *)lookup->args[0].l =
        (struct fb_code_origin){.retention = FB_CODE_DEPENDENCY, .module = 17};
  } else {
    assert(!strcmp(lookup->sig, "host_symbol"));
  }
  return 0;
}

struct host_context *fh_context(JNIEnv *env, struct gw_loader_error *error) {
  (void)error;
  assert(!borrowed_lookup);
  context.env = env;
  return &context;
}

int gw_loader_fail(struct gw_loader_error *error, int code, const char *text) {
  return gw_dlopen_fail(error, code, text);
}

void fh_drop_locals(struct host_context *c, int depth) {
  assert(depth > 0 && depth == c->local_depth);
  dropped++;
}

int fh_check_bindings(uint64_t id) {
  assert(id == 17);
  checked++;
  cleanup[cleanup_count++] = 103;
  return fail_check ? GW_BINDING_BUSY : GW_BINDING_OK;
}

int release_bindings(uint64_t id) {
  assert(id == 17);
  released++;
  cleanup[cleanup_count++] = 101;
  return fail_release ? GW_BINDING_BUSY : GW_BINDING_OK;
}

int fh_rollback_bindings(uint64_t id) {
  assert(id == transaction_id && !gw_dlopen_scope_enter(id));
  rollback_attempts++;
  cleanup[cleanup_count++] = 102;
  return fail_retire ? GW_BINDING_BUSY : GW_BINDING_OK;
}

void sweep_ids(JNIEnv *env, int all) {
  (void)env;
  assert(!all && !pending);
  swept++;
}

int release_registrations(JNIEnv *env, uint64_t id) {
  (void)env;
  assert(id == (transaction_id ? transaction_id : 17) && !pending);
  if (transaction_id) {
    assert(!gw_dlopen_scope_enter(id));
  }
  cleanup[cleanup_count++] = 100;

  if (fail_unregister) {
    pending = 88;
    return JNI_ERR;
  }
  return JNI_OK;
}

int gw_loader_scope_enter(uint64_t id) {
  (void)id;
  abort(); /* These lookups have no independently loaded provider. */
}

int gw_loader_scope_leave(uint64_t id) {
  (void)id;
  abort();
}

struct binding *make_binding(uint64_t id, uintptr_t guest,
                             const struct fb_code_origin *origin,
                             const char *sig, struct gw_loader_error *error) {
  (void)error;
  assert(id == 17 && guest == 31 && !strcmp(sig, "()I"));
  assert(origin->retention == FB_CODE_DEPENDENCY);
  binding.code = (void *)(uintptr_t)32;
  return &binding;
}

static void complete_command(void) {
  struct fb_call *command = fb_call_at(&bridge.ctx[0], context.depth - 1);
  int sequence = atomic_load_explicit(&command->request, memory_order_acquire);

  if (atomic_load(&stall)) {
    atomic_store_explicit(&published, 1, memory_order_release);
    return;
  }

  assert(sequence != atomic_load(&command->response));
  if (fb_mutates_guest_tls(command->op)) {
    assert(command->tls_epoch == 9);
  }
  operations[operation_count++] = command->op;
  cleanup[cleanup_count++] = command->op;

  if (command->op == FB_LOAD) {
    if (hold_load_scope) {
      assert(gw_dlopen_scope_enter(command->module));
    }
    command->result.i = reject_load ? (jint)0x00190000 : load_version;
    if (throw_load) {
      pending = 42;
    }
  }
  if (command->op == FB_ABORT_LOAD && throw_abort) {
    assert(!pending);
    pending = 43;
  }
  if (command->op == FB_OWNER && context.depth == 2) {
    strcpy(command->diagnostic, "nested reply");
  }
  if (command->op == FB_LOOKUP) {
    command->result.j = 31;
    if (command->args[0].l) {
      *(struct fb_code_origin *)command->args[0].l = (struct fb_code_origin){
          .retention = FB_CODE_DEPENDENCY, .module = 17};
    }
  }
  if (command->op == FB_PREPARE_UNLOAD && throw_prepare) {
    pending = 77;
  }
  if (command->op == FB_PREPARE_UNLOAD && hook_unbind_fail) {
    assert(context.unloading_module == command->module &&
           !context.unload_unbind_failed);
    context.unload_unbind_failed = 1;
    gw_dlopen_quarantine();
  }
  if (command->op == FB_UNLOAD && throw_close) {
    pending = 99;
  }
  if (command->op == fail_command) {
    command->error = 9;
    snprintf(command->diagnostic, sizeof command->diagnostic,
             "controlled Guest failure");
  }

  atomic_store_explicit(&command->response, sequence, memory_order_release);
}

static void command_notify(struct fb_event *event) {
  fb_event_notify(event);
  if (complete_on_notify == 1 ||
      (complete_on_notify == 2 && context.depth > 1)) {
    complete_command();
  }
}

static void open_during_onload(void) {
  struct fb_call *outer = fb_call_at(&bridge.ctx[0], 0);
  assert(outer->op == FB_LOAD && outer->module == context.module &&
         context.local_depth == 1 &&
         atomic_load(&outer->request) != atomic_load(&outer->response));
  uint64_t parent = outer->module;
  assert(gw_dlopen_scope_enter(parent));

  FILE *image = tmpfile();
  assert(image);
  char path[64];
  snprintf(path, sizeof path, "/proc/self/fd/%d", fileno(image));
  struct gw_loader_error error = {0};
  struct gw_dlopen_library library = {0};
  const struct gw_dlopen_api_v1 *loader =
      gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *loader);
  assert(loader->open(&environment, path, GW_OPEN_GUEST, &library, &error) ==
         GW_OK);
  assert(!fclose(image));
  assert(!error.code && library.metadata == JNI_VERSION_1_8);
  nested_module = library.handle;

  assert(nested_module != parent &&
         loader->module_state(nested_module) == GW_MODULE_LIVE &&
         loader->module_state(parent) == GW_MODULE_LOADING);
  assert(context.module == parent && context.local_depth == 1 &&
         context.depth == 1 &&
         atomic_load(&outer->request) != atomic_load(&outer->response));
  assert(gw_dlopen_scope_leave(parent));

  /* The parent now rejects while the independently committed child stays
     live. Abort may raise a second exception while cleaning up the parent. */
  reject_load = throw_load = throw_abort = 1;
}

void full_host_poll(void) {
  host_polls++;
  if (nested_load && context.depth == 1) {
    nested_load = 0;
    open_during_onload();
  }
  if (nested_callback && context.depth == 1) {
    /* Simulate Java re-entering a native method while the outer Guest call
       awaits its synchronous JNI callback. The two frames must stay distinct.
     */
    nested_callback = 0;
    struct fb_call *outer = fb_call_at(&bridge.ctx[0], 0);
    assert(atomic_load(&outer->request) != atomic_load(&outer->response));
    fh_command(&context, FB_OWNER, 0, NULL, NULL);
    assert(context.depth == 1 && !context.command_error);
    assert(!strcmp(context.diagnostic, "nested reply"));
    assert(atomic_load(&outer->request) != atomic_load(&outer->response));
  }
  complete_command();
}

static int resolve_image(void *unused, const char *path,
                         char image[GW_LOADER_PATH],
                         struct gw_loader_error *error, void *image_context) {
  (void)unused;
  (void)error;
  (void)image_context;
  snprintf(image, GW_LOADER_PATH, "%s", path);
  return GW_OK;
}

static int load_transaction(void *env, uint64_t id, const char *image,
                            int32_t *version, struct gw_loader_error *error) {
  if (!context.local_depth) {
    transaction_id = id;
  }
  *version = fh_transport_load(env, id, image, error);
  return *version == JNI_ERR ? GW_ERROR : GW_OK;
}

static int unexpected_close(void *env, uint64_t id,
                            struct gw_loader_error *error) {
  (void)env;
  (void)id;
  (void)error;
  abort();
}

static int unexpected_find(void *env, uint64_t id, const char *name,
                           const char *descriptor, void **entry,
                           struct gw_loader_error *error) {
  (void)env;
  (void)id;
  (void)name;
  (void)descriptor;
  (void)entry;
  (void)error;
  abort();
}

static uint64_t current_module(void *env) {
  (void)env;
  return context.module;
}

static jint open_image(struct gw_loader_error *error) {
  struct gw_dlopen_config config = {
      .transport = {load_transaction, unexpected_close, unexpected_find,
                    current_module},
      .resolve_image = resolve_image};
  assert(gw_dlopen_configure(&config, error) == GW_OK);
  assert(gw_dlopen_activate(error) == GW_OK);

  const struct gw_dlopen_api_v1 *loader =
      gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *loader);
  struct gw_dlopen_library result;
  if (loader->open(&environment, "/proc/self/exe", GW_OPEN_GUEST, &result,
                   error) != GW_OK) {
    assert(!result.handle && !result.metadata);
    return JNI_ERR;
  }
  return result.metadata;
}

static void scenario(unsigned test) {
  struct gw_loader_error error = {0};
  context.env = &environment;

  if (test == 0) {
    assert(open_image(&error) == JNI_VERSION_1_8);
    assert(operation_count == 2 && operations[0] == FB_LOAD &&
           operations[1] == FB_COMMIT_LOAD);
    assert(!gw_dlopen_is_quarantined() && !released);
  } else if (test == 1 || test == 2) {
    reject_load = throw_load = 1;
    fail_unregister = test == 2;
    assert(open_image(&error) == JNI_ERR);
    assert(pending == 42); /* Cleanup failure must not replace original. */
    assert(operation_count == (test == 1 ? 2 : 1));
    assert(rollback_attempts == (test == 1 ? 1 : 0) && !released);
    if (test == 1) {
      assert(cleanup_count == 4 && cleanup[0] == FB_LOAD && cleanup[1] == 100 &&
             cleanup[2] == 102 && cleanup[3] == FB_ABORT_LOAD && swept == 1);
    }
    assert(gw_dlopen_is_quarantined() == (test == 2));
  } else if (test >= 3 && test <= 6) {
    fail_unregister = test == 4;
    fail_command = test == 5 ? FB_PREPARE_UNLOAD : test == 6 ? FB_UNLOAD : 0;
    throw_prepare = throw_close = 1;
    int rc = fh_transport_close(&environment, 17, &error);
    assert(pending == 77);
    assert(rc == (test == 3 ? GW_OK : GW_ERROR));
    assert(released == (test == 3 ? 1 : 0));
    assert(operations[0] == FB_PREPARE_UNLOAD);
    assert(operation_count == (test == 3 || test == 6 ? 2 : 1));
    if (test == 3) {
      assert(cleanup_count == 5 && cleanup[0] == FB_PREPARE_UNLOAD &&
             cleanup[1] == 100 && cleanup[2] == 103 &&
             cleanup[3] == FB_UNLOAD && cleanup[4] == 101);
    }
    if (test == 6) {
      assert(error.code == GW_E_QUARANTINED &&
             !strcmp(error.message, "controlled Guest failure"));
    }
  } else if (test == 7 || test == 8) {
    reject_load = 1;
    fail_command = FB_ABORT_LOAD;
    if (test == 8) {
      reject_load = 0;
      fail_command = FB_COMMIT_LOAD;
    }
    assert(open_image(&error) == JNI_ERR);
    assert(!released && !swept && gw_dlopen_is_quarantined());
    assert(rollback_attempts == (test == 7 ? 1 : 0));
  } else if (test == 9) {
    char long_sig[FB_SYMBOL_CAPACITY + 1];
    memset(long_sig, 'I', FB_SYMBOL_CAPACITY);
    long_sig[FB_SYMBOL_CAPACITY] = 0;
    struct fb_call *slot = &bridge.ctx[0].call[0];

    fh_command(&context, FB_NATIVE, 0, long_sig, NULL);
    assert(context.command_error == GW_E_ARGUMENT &&
           !strcmp(exception_type, "java/lang/IllegalArgumentException"));
    assert(!atomic_load(&slot->request) && !operation_count && !context.depth);

    pending = 0;
    fh_command(&context, FB_LOOKUP, 0, long_sig, NULL);
    assert(context.command_error == GW_E_CAPACITY &&
           !strcmp(exception_type, "java/lang/IllegalArgumentException"));
    assert(!atomic_load(&slot->request) && !operation_count);

    char wide[GW_JNI_MAX_ARGS + 5];
    wide[0] = '(';
    memset(wide + 1, 'I', GW_JNI_MAX_ARGS + 1);
    memcpy(wide + GW_JNI_MAX_ARGS + 2, ")I", 3);
    pending = 0;
    fh_command(&context, FB_NATIVE, 0, wide, NULL);
    assert(context.command_error == GW_E_CAPACITY &&
           !strcmp(exception_type, "java/lang/IllegalArgumentException"));
    assert(!atomic_load(&slot->request) && !operation_count);

    pending = 0;
    context.depth = FB_DEPTH;
    fail_pages = 1;
    fh_command(&context, FB_NATIVE, 0, "()I", NULL);
    assert(context.command_error == GW_E_CAPACITY &&
           !strcmp(exception_type, "java/lang/OutOfMemoryError"));

    fail_pages = 0;
    context.depth = pending = 0;
    context.emergency = 1;
    fh_command(&context, FB_NATIVE, 0, "()I", NULL);
    assert(context.command_error == GW_E_CAPACITY &&
           !atomic_load(&slot->request));

    context.emergency = pending = 0;
    atomic_store(&slot->request, INT_MAX);
    atomic_store(&slot->response, INT_MAX);
    strcpy(slot->sig, "stale-signature");
    fh_command(&context, FB_OWNER, 0, NULL, NULL);
    assert(atomic_load(&slot->response) == INT_MIN && !slot->sig[0]);
    return;
  } else if (test == 11) {
    load_version = 0x00090000; /* Host negotiated 1.8, Guest returned JNI9. */
    assert(open_image(&error) == JNI_ERR);
    assert(!gw_dlopen_is_quarantined() && rollback_attempts == 1 &&
           error.code == GW_E_VERSION);
    return;
  } else if (test == 18 || test == 19) {
    reject_load = throw_load = 1;
    hold_load_scope = test == 18;
    fail_retire = test == 19;
    assert(open_image(&error) == JNI_ERR);
    assert(pending == 42 && error.code == GW_E_QUARANTINED &&
           gw_dlopen_is_quarantined() && operation_count == 1 && !swept);
    assert(rollback_attempts == fail_retire &&
           cleanup_count == (fail_retire ? 3 : 1));
    if (hold_load_scope) {
      assert(gw_dlopen_scope_leave(transaction_id));
    }
    return;
  } else if (test == 23) {
    nested_load = 1;
    assert(open_image(&error) == JNI_ERR);
    assert(error.code == GW_E_VERSION && pending == 42 &&
           discarded_abort_exception == 1 && !gw_dlopen_is_quarantined());
    assert(!nested_load && nested_module && rollback_attempts == 1 &&
           swept == 1 && operation_count == 4 && operations[0] == FB_LOAD &&
           operations[1] == FB_COMMIT_LOAD && operations[2] == FB_LOAD &&
           operations[3] == FB_ABORT_LOAD);
    assert(pushed == 2 && popped == 2 && dropped == 2 && !context.depth &&
           !context.local_depth && !context.module);

    const struct gw_dlopen_api_v1 *loader =
        gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *loader);
    assert(loader->module_state(transaction_id) == GW_MODULE_STALE &&
           loader->module_state(nested_module) == GW_MODULE_LIVE);
    return;
  } else if (test >= 20 && test <= 22) {
    fail_check = test == 20;
    fail_release = test == 21;
    hook_unbind_fail = test == 22;
    throw_prepare = 1;
    const uint64_t enclosing_unload = hook_unbind_fail ? 31 : 0;
    context.unloading_module = enclosing_unload;
    context.unload_unbind_failed = hook_unbind_fail;

    assert(fh_transport_close(&environment, 17, &error) == GW_ERROR);
    assert(pending == 77 && error.code == GW_E_QUARANTINED &&
           gw_dlopen_is_quarantined() &&
           context.unloading_module == enclosing_unload &&
           context.unload_unbind_failed == hook_unbind_fail && !swept);
    assert(checked == !hook_unbind_fail && released == fail_release);
    assert(operation_count == (fail_release ? 2 : 1));
    assert(strstr(error.message, hook_unbind_fail ? "unregister"
                                 : fail_release   ? "after dlclose"
                                                  : "before dlclose"));
    return;
  } else if (test == 12) {
    assert(gw_jni_boot_capabilities(GW_JNI_SERVICE_ADOPTED) == 5);
    assert(gw_jni_boot_capabilities(GW_JNI_SERVICE_BORROWED) == 101);
    assert(gw_jni_boot_capabilities(GW_JNI_SERVICE_NATIVE_UNWIND) == 31);
    assert(!gw_jni_boot_capabilities(0));
    const uint8_t identity[32] = {23};
    const struct gw_jni_wire_layout layout = {
        .architecture = GW_JNI_ARCH_AARCH64,
        .contexts = FB_CONTEXTS,
        .frames = FB_DEPTH,
        .modules = FB_MODULES,
        .page_items = FB_PAGE_ITEMS};
    struct gw_jni_bootstrap boot = {.magic = GW_JNI_BOOTSTRAP_MAGIC,
                                    .version = GW_JNI_BOOTSTRAP_VERSION,
                                    .size = sizeof boot,
                                    .identity = {23},
                                    .layout = layout,
                                    .required = 1,
                                    .session_address = 8};

    assert(gw_jni_boot_status(&boot) == EAGAIN);
    assert(gw_jni_boot_validate(&boot, &layout, &identity, 1) == 0);
    assert(gw_jni_boot_validate(&boot, &layout, &identity, 0) == EPROTO);
    for (size_t i = 0; i < sizeof layout; i += sizeof(uint32_t)) {
      ((unsigned char *)&boot.layout)[i] ^= 1;
      assert(gw_jni_boot_validate(&boot, &layout, &identity, 1) == EPROTO);
      ((unsigned char *)&boot.layout)[i] ^= 1;
    }

    boot.identity[31] = 1;
    int error = gw_jni_boot_validate(&boot, &layout, &identity, 1);
    assert(error == ELIBBAD);
    gw_jni_boot_complete(&boot, error, 0);
    assert(gw_jni_boot_status(&boot) == ELIBBAD);
    assert(!boot.accepted);

    boot.identity[31] = 0;
    boot.version++;
    assert(gw_jni_boot_validate(&boot, &layout, &identity, 1) == EPROTO);
    boot.version--;
    gw_jni_boot_complete(&boot, 0, 1);
    assert(gw_jni_boot_status(&boot) == 0);
    return;
  } else if (test == 13) {
    complete_on_notify = 1;
    for (int i = 0; i < 4; i++) {
      jvalue result = fh_command(&context, FB_LOOKUP, 0, "symbol", NULL);
      assert(result.j == 31 && !context.depth && !context.command_error);
    }
    assert(!host_polls && operation_count == 4);
    return;
  } else if (test == 14 || test == 16) {
    complete_on_notify = test == 16 ? 2 : 0;
    nested_callback = 1;
    fh_command(&context, FB_OWNER, 0, NULL, NULL);
    assert(host_polls == (test == 16 ? 1 : 2) && operation_count == 2 &&
           !context.depth && !context.diagnostic[0]);
    return;
  } else if (test == 15) {
    complete_on_notify = 1;
    fail_command = FB_NATIVE;
    fh_command(&context, FB_NATIVE, 0, "()I", NULL);
    assert(!host_polls && operation_count == 1 && !context.depth);
    assert(context.command_error == 9 && pending &&
           !strcmp(context.diagnostic, "controlled Guest failure"));
    return;
  } else if (test == 17) {
    borrowed_lookup = 1;
    void *entry = NULL;
    assert(fh_transport_find(&environment, 17, "host_symbol", "()I", &entry,
                             &error) == GW_NOT_FOUND);
    assert(!entry && !pending && !error.code && owner_lookups == 1);
    assert(fh_transport_find(&environment, 17, "symbol", "()I", &entry,
                             &error) == GW_OK);
    assert(entry == binding.code && !pending && owner_lookups == 2);
    assert(!gw_host_current && !operation_count);

    entry = NULL;
    gw_dlopen_quarantine();
    assert(fh_transport_find(&environment, 17, "host_symbol", "()I", &entry,
                             &error) == GW_ERROR);
    assert(!entry && error.code == GW_E_QUARANTINED && owner_lookups == 2);
    return;
  } else {
    assert(test == 10);
    void *entry = NULL;
    fail_command = FB_LOOKUP;
    assert(fh_transport_find(&environment, 17, "symbol", "()I", &entry,
                             &error) == GW_ERROR);
    assert(error.code == GW_E_BRIDGE && !entry);
    return;
  }

  assert(pushed == 1 && popped == 1 && dropped == 1 && !context.module &&
         !context.local_depth);
  if (gw_dlopen_is_quarantined()) {
    assert(error.code == GW_E_QUARANTINED && error.message[0]);
    int before = operation_count;
    pending = 0;
    assert(fh_transport_close(&environment, 17, &error) == GW_ERROR);
    assert(operation_count == before);
    assert(gw_dlopen_stop(&error) == GW_ERROR &&
           error.code == GW_E_QUARANTINED);
  }
}

/* Watchdog runs outside the blocked caller. Quarantine is a refusal gate,
   never an acknowledgement that the Guest stopped using borrowed memory. */
static void *watch_pending(void *unused) {
  (void)unused;
  while (!atomic_load_explicit(&published, memory_order_acquire)) {
    sched_yield();
  }

  struct fb_call *call = &bridge.ctx[0].call[0];
  int sequence = atomic_load_explicit(&call->request, memory_order_acquire);
  assert(sequence != atomic_load(&call->response));

  gw_dlopen_quarantine();
  fb_event_notify(&bridge.ctx[0].host_event);
  usleep(25000); /* Test observation window, not a production deadline. */

  assert(!atomic_load(&returned) && context.depth == 1);
  assert(sequence != atomic_load(&call->response));
  int *borrowed = (int *)call->args[0].l;
  assert(*borrowed == 73 && !released && !dropped && !popped);
  assert(write(monitor_fd, "P", 1) == 1);

  if (!lose_reply) {
    *borrowed = 94;
    call->result.i = *borrowed;
    atomic_store_explicit(&call->response, sequence, memory_order_release);
    fb_event_notify(&bridge.ctx[0].host_event);
  }
  return NULL;
}

static void pending_case(int lost) {
  int channel[2];
  assert(!pipe(channel));
  pid_t pid = fork();
  assert(pid >= 0);

  if (!pid) {
    close(channel[0]);
    monitor_fd = channel[1];
    lose_reply = lost;
    context.env = &environment;
    int borrowed = 73;
    jvalue args[FB_ARGS + 2] = {{.l = (jobject)&borrowed}};
    atomic_store(&stall, 1);
    pthread_t watcher;
    assert(!pthread_create(&watcher, NULL, watch_pending, NULL));

    jvalue result = fh_command(&context, FB_NATIVE, 0, "()I", args);
    atomic_store(&returned, 1);
    assert(!lost && result.i == 94 && borrowed == 94 && !context.depth);
    assert(!pthread_join(watcher, NULL));
    assert(gw_dlopen_is_quarantined());

    fh_command(&context, FB_NATIVE, 0, "()I", NULL);
    assert(context.command_error == GW_E_QUARANTINED);
    assert(write(monitor_fd, "D", 1) == 1);
    _exit(0);
  }

  close(channel[1]);
  struct pollfd event = {.fd = channel[0], .events = POLLIN};
  char stage = 0;
  int ready = poll(&event, 1, 5000);
  int observed = ready > 0 && read(channel[0], &stage, 1) == 1 && stage == 'P';

  if (lost || !observed) {
    /* Only the test supervisor terminates its disposable child process. */
    assert(!kill(pid, SIGKILL));
  } else {
    ready = poll(&event, 1, 5000);
    if (ready <= 0 || read(channel[0], &stage, 1) != 1 || stage != 'D') {
      kill(pid, SIGKILL);
      observed = 0;
    }
  }

  int status;
  assert(waitpid(pid, &status, 0) == pid);
  close(channel[0]);
  assert(observed);

  if (lost) {
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
  } else {
    assert(WIFEXITED(status) && !WEXITSTATUS(status));
  }
}

int main(void) {
  for (unsigned test = 0; test < 24; test++) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
      scenario(test);
      _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
      fprintf(stderr, "scenario %u failed\n", test);
      abort();
    }
  }

  pending_case(0);
  pending_case(1);

  puts(
      "{\"result\":\"PASS\",\"scenarios\":26,\"cleanup_order\":true,"
      "\"nested_onload\":true,"
      "\"completed_reply_skips_poll\":true,\"nested_callback\":true,"
      "\"quarantine\":true,\"exception_preserved\":true,"
      "\"pending_call_retained\":true,\"late_reply\":true,"
      "\"supervisor_disposal\":true,\"borrowed_lookup_without_carrier\":true}");
}
