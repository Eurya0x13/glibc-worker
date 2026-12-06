/* Load/close transaction phases. VM entry retirement must succeed while the
   Guest image is still mapped; uncertainty is terminal for this bridge. */
#include <stdio.h>
#include <errno.h>
#include "host_internal.h"
#include "binding_store.h"
#include "load_transaction.h"
#include "close_transaction.h"
#include "dlopen_backend.h"
#ifdef GW_DOMAIN_JNI
#include "domain_runtime.h"
#endif

/* Open a loader transaction on the calling context: quarantine gate, then a
   fresh 1024-local frame with the module and depth saved. Fails before
   mutating the context, so the caller never unwinds a half-installed
   transaction. */
static int enter_frame(struct host_context *c, uint64_t id,
                       struct load_frame *saved,
                       struct gw_loader_error *error) {
  if (gw_dlopen_is_quarantined()) {
    return gw_loader_fail(error, GW_E_QUARANTINED,
                          "Guest bridge quarantined; discard process");
  }
#ifdef GW_DOMAIN_JNI
  if (gw_domain_loader_begin()) {
    return gw_loader_fail(error, GW_E_BUSY, "Borrowed JNI carrier is busy");
  }
#endif

  *saved = (struct load_frame){c->module, c->local_depth};
  if ((*c->env)->PushLocalFrame(c->env, 1024) != JNI_OK) {
#ifdef GW_DOMAIN_JNI
    gw_domain_loader_end();
#endif
    return gw_loader_fail(error, GW_E_BRIDGE,
                          "Cannot create loader local frame");
  }

  c->module = id;
  c->local_depth++;
  return GW_OK;
}

/* Close the transaction: pop the frame, retire every local minted inside it,
   restore the saved module and depth. */
static void leave_frame(struct host_context *c, struct load_frame saved) {
  (*c->env)->PopLocalFrame(c->env, NULL);
  fh_drop_locals(c, saved.local_depth + 1);
  c->local_depth = saved.local_depth;
  c->module = saved.module;
#ifdef GW_DOMAIN_JNI
  gw_domain_loader_end();
#endif
}

/* Detach the pending exception (or return NULL) so cleanup JNI may run. */
static jthrowable take_exception(JNIEnv *env) {
  jthrowable pending = (*env)->ExceptionOccurred(env);
  if (pending) {
    (*env)->ExceptionClear(env);
  }
  return pending;
}

/* Re-raise the rollback's cause after cleanup, discarding any exception the
   cleanup itself raised. */
static void restore_exception(JNIEnv *env, jthrowable original) {
  if (original) {
    /* Cleanup may itself fail. Preserve the exception that caused rollback. */
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionClear(env);
    }
    (*env)->Throw(env, original);
    (*env)->DeleteLocalRef(env, original);
  }
}

/* Terminal outcome: quarantine the bridge; retained resources are never
   freed after this. */
static int quarantine(struct gw_loader_error *error, const char *reason) {
  gw_dlopen_quarantine();
  return gw_loader_fail(error, GW_E_QUARANTINED, reason);
}

struct load_request {
  struct host_context *context;
  JNIEnv *env, *rollback_env;
  const char *image;
  uint64_t module;
  struct gw_loader_error *error;
  struct gw_loader_error rollback_error;
};

static int load_enter(void *opaque, struct load_frame *frame) {
  struct load_request *load = opaque;
  return enter_frame(load->context, load->module, frame, load->error) == GW_OK;
}

static void load_leave(void *opaque, const struct load_frame *frame) {
  struct load_request *load = opaque;
  leave_frame(load->context, *frame);
}

static jint open_image(void *opaque) {
  struct load_request *load = opaque;
  struct host_context *c = load->context;
  JNIEnv *env = load->env;
  jvalue args[] = {{.l = (jobject)load->image}};
  jint version = fh_command(c, FB_LOAD, 0, NULL, args).i;

  return !c->command_error && gw_jni_accepts(gw_host_jni_version, version) &&
                 !(*env)->ExceptionCheck(env)
             ? version
             : JNI_ERR;
}

static int load_step(void *opaque, enum fh_load_step step) {
  struct load_request *load = opaque;
  struct host_context *c = load->context;

  switch (step) {
    case FH_LOAD_COMMIT:
      fh_command(c, FB_COMMIT_LOAD, 0, NULL, NULL);
      return !c->command_error;
    case FH_LOAD_STOP_ADMISSION:
      if (gw_dlopen_begin_load_rollback(load->module, &load->rollback_error) !=
          GW_OK) {
        return 0;
      }
      load->rollback_env = c->env;
      return 1;
    case FH_LOAD_UNBIND:
      return release_registrations(load->rollback_env, load->module) == JNI_OK;
    case FH_LOAD_RETIRE_BINDINGS:
      return fh_rollback_bindings(load->module) == GW_BINDING_OK;
    case FH_LOAD_ABORT:
      fh_command(c, FB_ABORT_LOAD, 0, NULL, NULL);
      return !c->command_error;
    case FH_LOAD_SWEEP:
      sweep_ids(load->rollback_env, 0);
      return 1;
    case FH_LOAD_COPY_ROLLBACK_ERROR:
      if (load->rollback_error.code && load->error) {
        *load->error = load->rollback_error;
      }
      return 1;
  }
  return 0;
}

static void reject_load(void *opaque) {
  struct load_request *load = opaque;
  struct host_context *c = load->context;
  int code = c->diagnostic[0] ? GW_E_LOAD : GW_E_VERSION;
  if (c->command_error == ENOTSUP || c->command_error == ENOEXEC) {
    code = GW_E_IMAGE;
  } else if (c->command_error) {
    code = GW_E_BRIDGE;
  }

  gw_loader_fail(
      load->error, code,
      c->diagnostic[0]
          ? c->diagnostic
          : "Guest JNI_OnLoad version rejected or exception pending");
}

static void quarantine_load(void *opaque, const char *message, int rollback) {
  struct load_request *load = opaque;
  quarantine(rollback ? &load->rollback_error : load->error,
             message ? message : load->context->diagnostic);
}

static jthrowable take_load_exception(void *opaque) {
  struct load_request *load = opaque;
  return take_exception(load->rollback_env);
}

static void discard_load_exception(void *opaque, jthrowable exception) {
  struct load_request *load = opaque;
  JNIEnv *env = load->rollback_env;
  (*env)->DeleteLocalRef(env, exception);
}

static void restore_load_exception(void *opaque, jthrowable exception) {
  struct load_request *load = opaque;
  restore_exception(load->rollback_env, exception);
}

static const struct fh_load_operations load_operations = {
    .enter = load_enter,
    .leave = load_leave,
    .open = open_image,
    .step = load_step,
    .is_quarantined = gw_dlopen_is_quarantined,
    .reject = reject_load,
    .quarantine = quarantine_load,
    .take_exception = take_load_exception,
    .discard_exception = discard_load_exception,
    .restore_exception = restore_load_exception};

jint fh_transport_load(JNIEnv *env, uint64_t id, const char *image,
                       struct gw_loader_error *error) {
  struct host_context *c = fh_context(env, error);
  if (!c) {
    return JNI_ERR;
  }

  struct load_request load = {
      .context = c, .env = env, .image = image, .module = id, .error = error};
  return gw_host_load_transaction(&load, &load_operations);
}

struct close_context {
  struct host_context *host;
  JNIEnv *env, *command_env;
  struct gw_loader_error *error;
};

static int close_step(void *opaque, uint64_t module,
                      enum fh_close_phase phase) {
  struct close_context *close = opaque;
  struct host_context *c = close->host;
  JNIEnv *env = c->env;

  switch (phase) {
    case FH_CLOSE_PREPARE:
      close->command_env = env;
      fh_command(c, FB_PREPARE_UNLOAD, 0, NULL, NULL);
      return 1;
    case FH_CLOSE_UNBIND:
      return release_registrations(env, module) == JNI_OK;
    case FH_CLOSE_CHECK:
      return fh_check_bindings(module) == GW_BINDING_OK;
    case FH_CLOSE_ELF:
      close->command_env = env;
      fh_command(c, FB_UNLOAD, 0, NULL, NULL);
      return 1;
    case FH_CLOSE_RELEASE:
      return release_bindings(module) == GW_BINDING_OK;
    case FH_CLOSE_COMPLETE:
      return 0;
  }
  return 0;
}

static const char *close_failure(enum fh_close_phase phase,
                                 const struct host_context *c) {
  switch (phase) {
    case FH_CLOSE_PREPARE:
      return c->diagnostic[0] ? c->diagnostic
                              : "Guest unload preparation failed";
    case FH_CLOSE_UNBIND:
      return "Unload cannot unregister VM entries";
    case FH_CLOSE_CHECK:
      return "Unload found active native trampolines before dlclose";
    case FH_CLOSE_ELF:
      return c->diagnostic[0] ? c->diagnostic : "Guest dlclose failed";
    case FH_CLOSE_RELEASE:
      return "Unload could not retire native trampolines after dlclose";
    case FH_CLOSE_COMPLETE:
      break;
  }
  return "Unknown Guest close failure";
}

static void *close_take_exception(void *opaque) {
  const struct close_context *close = opaque;
  return take_exception(close->command_env);
}

static void close_discard_exception(void *opaque, void *exception) {
  const struct close_context *close = opaque;
  JNIEnv *env = close->command_env;
  (*env)->DeleteLocalRef(env, exception);
}

static void close_restore_exception(void *opaque, void *exception) {
  const struct close_context *close = opaque;
  restore_exception(close->env, exception);
}

static int close_finish(void *opaque, enum fh_close_phase phase) {
  const struct close_context *close = opaque;
  if (phase != FH_CLOSE_COMPLETE) {
    return quarantine(close->error, close_failure(phase, close->host));
  }

  sweep_ids(close->env, 0);
  return GW_OK;
}

static const struct fh_close_ops close_ops = {
    .quarantined = gw_dlopen_is_quarantined,
    .step = close_step,
    .take_exception = close_take_exception,
    .discard_exception = close_discard_exception,
    .restore_exception = close_restore_exception,
    .finish = close_finish,
};

static int close_image(JNIEnv *env, struct host_context *c, uint64_t id,
                       struct gw_loader_error *error) {
  struct load_frame saved;
  if (!c) {
    return GW_ERROR;
  }
  if (enter_frame(c, id, &saved, error) != GW_OK) {
    return GW_ERROR;
  }

  struct close_context close = {.host = c, .env = env, .error = error};
  const struct fh_close_hook hook = {
      &c->unloading_module, &c->unload_unbind_failed, &c->command_error};
  int rc = gw_host_close_transaction(&close, id, &hook, &close_ops);
  leave_frame(c, saved);
  return rc;
}

int fh_transport_close(JNIEnv *env, uint64_t id,
                       struct gw_loader_error *error) {
#ifdef GW_DOMAIN_JNI
  int temporary = gw_domain_borrowed() && !gw_host_current;
  if (temporary) {
    int busy = gw_loader_on_retirement_thread() ? gw_domain_loader_wait()
                                                : gw_domain_loader_begin();
    if (busy) {
      return gw_loader_fail(error, GW_E_BUSY, "Borrowed JNI carrier is busy");
    }
    struct host_context *c = fh_context(env, error);
    int rc = close_image(env, c, id, error);
    if (c && !gw_dlopen_is_quarantined() && gw_domain_release_context()) {
      rc = quarantine(error, "Cannot retire the unload carrier");
    }
    gw_domain_loader_end();
    return rc;
  }
#endif

  return close_image(env, fh_context(env, error), id, error);
}

static int lookup_symbol(JNIEnv *env, uint64_t id, const char *symbol,
                         uintptr_t *address, struct fb_code_origin *origin,
                         struct gw_loader_error *error) {
#ifdef GW_DOMAIN_JNI
  if (gw_domain_borrowed()) {
    if (gw_dlopen_is_quarantined()) {
      return gw_loader_fail(error, GW_E_QUARANTINED,
                            "Guest bridge quarantined; discard process");
    }
    struct fb_call lookup = {.op = FB_LOOKUP, .module = id};
    lookup.args[0].l = (jobject)origin;
    size_t length = strnlen(symbol, sizeof lookup.sig);
    if (length == sizeof lookup.sig) {
      return gw_loader_fail(error, GW_E_ARGUMENT, "Guest symbol is too long");
    }
    memcpy(lookup.sig, symbol, length + 1);

    /* The module borrow pins this image. The owner serializes dlsym with ELF
     * mutations, so the requesting VM thread needs no carrier admission. */
    int status = gw_domain_owner_lookup(&lookup);
    if (lookup.error == GW_DOMAIN_ELF_UNCERTAIN) {
      return quarantine(error, lookup.diagnostic);
    }
    if (status || lookup.error) {
      return gw_loader_fail(error, GW_E_BRIDGE, "Guest owner lookup failed");
    }
    *address = (uintptr_t)lookup.result.j;
    return GW_OK;
  }
#endif

  struct host_context *c = fh_context(env, error);
  if (!c) {
    return GW_ERROR;
  }

  uint64_t previous = c->module;
  c->module = id;
  jvalue args[] = {{.l = (jobject)origin}};
  jvalue found = fh_command(c, FB_LOOKUP, 0, symbol, args);
  c->module = previous;

  if (c->command_error) {
    return gw_loader_fail(
        error, GW_E_BRIDGE,
        c->diagnostic[0] ? c->diagnostic : "Guest lookup failed");
  }
  *address = (uintptr_t)found.j;
  return GW_OK;
}

/* The requesting context may be a JVM probe for an unrelated Host method.
 * Bind only a real GNU export while the loader still holds the image borrow. */
int fh_transport_find(JNIEnv *env, uint64_t id, const char *symbol,
                      const char *descriptor, void **entry,
                      struct gw_loader_error *error) {
  uintptr_t address;
  struct fb_code_origin origin = {0};
  int rc = lookup_symbol(env, id, symbol, &address, &origin, error);
  if (rc != GW_OK) {
    return rc;
  }
  if (gw_dlopen_is_quarantined()) {
    return gw_loader_fail(error, GW_E_QUARANTINED,
                          "Guest bridge quarantined; discard process");
  }
  if (!address) {
    return GW_NOT_FOUND;
  }
  if (origin.retention == FB_CODE_UNKNOWN) {
    return gw_loader_fail(error, GW_E_IMAGE,
                          "Cannot prove Guest symbol code provenance");
  }
  uint64_t provider =
      origin.retention == FB_CODE_INDEPENDENT ? origin.module : 0;
  if (origin.retention == FB_CODE_INDEPENDENT &&
      (!provider || !gw_loader_scope_enter(provider))) {
    return gw_loader_fail(error, GW_E_HANDLE,
                          "Guest symbol provider is not live");
  }

  struct binding *binding =
      make_binding(id, address, &origin, descriptor, error);
  if (provider) {
    gw_loader_scope_leave(provider);
  }
  if (!binding) {
    return GW_ERROR;
  }

  *entry = binding->code;
  return GW_OK;
}
