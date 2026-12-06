/* Load/close transaction phases. VM entry retirement must succeed while the
   Guest image is still mapped; uncertainty is terminal for this bridge. */
#include <stdio.h>
#include <errno.h>
#include "host_internal.h"
#include "binding_store.h"
#include "close_transaction.h"
#include "dlopen_backend.h"
#ifdef GW_DOMAIN_JNI
#include "domain_runtime.h"
#endif

struct load_frame {
  uint64_t module;
  int local_depth;
};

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

/* Keep the earliest failure; later exceptions from rollback steps are
   dropped. */
static void merge_exception(JNIEnv *env, jthrowable *original) {
  jthrowable next = take_exception(env);
  if (!*original) {
    *original = next;
  } else if (next) {
    (*env)->DeleteLocalRef(env, next);
  }
}

/* Terminal outcome: quarantine the bridge; retained resources are never
   freed after this. */
static int quarantine(struct gw_loader_error *error, const char *reason) {
  gw_dlopen_quarantine();
  return gw_loader_fail(error, GW_E_QUARANTINED, reason);
}

static void rollback_load(struct host_context *c, uint64_t id,
                          struct gw_loader_error *error) {
  if (gw_dlopen_begin_load_rollback(id, error) != GW_OK) {
    if (!gw_dlopen_is_quarantined()) {
      quarantine(error, "Guest rollback lost initialization ownership");
    }
    return;
  }

  JNIEnv *env = c->env;
  jthrowable pending = take_exception(env);
  if (release_registrations(env, id) != JNI_OK) {
    quarantine(error,
               "Load rollback cannot unregister VM entries; resources "
               "retained; discard process");
  } else if (fh_rollback_bindings(id) != GW_BINDING_OK) {
    quarantine(error, "Load rollback cannot retire private native bindings");
  } else {
    fh_command(c, FB_ABORT_LOAD, 0, NULL, NULL);
    merge_exception(env, &pending);
    if (c->command_error) {
      quarantine(error,
                 "Guest rollback failed; resources retained; discard process");
    } else {
      sweep_ids(env, 0);
    }
  }
  restore_exception(env, pending);
}

/* Guest load transaction: run JNI_OnLoad and commit on an accepted version;
   on rejection close admission before withdrawing native entries and ELF.
   Any uncertain rollback quarantines the process rather than freeing
   resources that may still be reachable. */
jint fh_transport_load(JNIEnv *env, uint64_t id, const char *image,
                       struct gw_loader_error *error) {
  struct host_context *c = fh_context(env, error);
  struct load_frame saved;
  if (!c || enter_frame(c, id, &saved, error) != GW_OK) {
    return JNI_ERR;
  }

  jvalue args[] = {{.l = (jobject)image}};
  jvalue out = fh_command(c, FB_LOAD, 0, NULL, args);
  int accepted = !c->command_error &&
                 gw_jni_accepts(gw_host_jni_version, out.i) &&
                 !(*env)->ExceptionCheck(env);
  if (accepted) {
    fh_command(c, FB_COMMIT_LOAD, 0, NULL, NULL);
    if (c->command_error) {
      quarantine(error,
                 "Guest commit failed; resources retained; discard process");
      accepted = 0;
    }
  } else if (gw_dlopen_is_quarantined()) {
    quarantine(error, c->diagnostic);
  } else {
    gw_loader_fail(
        error,
        c->command_error == ENOTSUP || c->command_error == ENOEXEC ? GW_E_IMAGE
        : c->command_error                                         ? GW_E_BRIDGE
        : c->diagnostic[0]                                         ? GW_E_LOAD
                           : GW_E_VERSION,
        c->diagnostic[0]
            ? c->diagnostic
            : "Guest JNI_OnLoad version rejected or exception pending");
    /* Keep the original load diagnostic after safe rollback. */
    struct gw_loader_error rollback_error = {0};
    rollback_load(c, id, &rollback_error);
    if (rollback_error.code && error) {
      *error = rollback_error;
    }
  }
  leave_frame(c, saved);
  return accepted ? out.i : JNI_ERR;
}

struct close_transaction {
  struct host_context *context;
  uint64_t module;
  jthrowable pending;
  int unbind_failed_in_hook;
};

static int close_step(void *opaque, int phase) {
  struct close_transaction *tx = opaque;
  struct host_context *c = tx->context;
  JNIEnv *env = c->env;
  if (gw_dlopen_is_quarantined()) {
    return 0;
  }

  switch (phase) {
    case FH_CLOSE_PREPARE: {
      uint64_t previous = c->unloading_module;
      int previous_error = c->unload_unbind_failed;
      c->unloading_module = tx->module;
      c->unload_unbind_failed = 0;
      fh_command(c, FB_PREPARE_UNLOAD, 0, NULL, NULL);
      tx->unbind_failed_in_hook = c->unload_unbind_failed;
      c->unload_unbind_failed = previous_error;
      c->unloading_module = previous;
      tx->pending = take_exception(env);
      return !c->command_error && !tx->unbind_failed_in_hook &&
             !gw_dlopen_is_quarantined();
    }
    case FH_CLOSE_UNBIND:
      return release_registrations(env, tx->module) == JNI_OK;
    case FH_CLOSE_CHECK:
      return fh_check_bindings(tx->module) == GW_BINDING_OK;
    case FH_CLOSE_ELF:
      fh_command(c, FB_UNLOAD, 0, NULL, NULL);
      merge_exception(env, &tx->pending);
      return !c->command_error;
    case FH_CLOSE_RELEASE:
      return release_bindings(tx->module) == GW_BINDING_OK;
  }
  return 0;
}

static const char *close_failure(int phase, const struct host_context *c) {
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
  }
  return "Unknown Guest close failure";
}

static int close_image(JNIEnv *env, struct host_context *c, uint64_t id,
                       struct gw_loader_error *error) {
  struct load_frame saved;
  if (!c) {
    return GW_ERROR;
  }
  if (enter_frame(c, id, &saved, error) != GW_OK) {
    return GW_ERROR;
  }

  struct close_transaction tx = {.context = c, .module = id};
  int phase = gw_host_close_transaction(&tx, close_step);
  if (tx.unbind_failed_in_hook) {
    phase = FH_CLOSE_UNBIND;
  }
  int rc = GW_OK;
  if (phase != FH_CLOSE_COMPLETE) {
    rc = quarantine(error, close_failure(phase, c));
  } else {
    sweep_ids(env, 0);
  }
  restore_exception(env, tx.pending);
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
