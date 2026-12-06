/* Host-side loader state machine: logical module handles, borrow accounting
   and load/close transactions. Real GNU work happens in the caller's
   transport on the Guest side; this layer owns no VM and pumps no JNI. */
#define _GNU_SOURCE
#include "dlopen_backend.h"
#include "elf_route.h"
#include "module_registry.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

/* Backend lifecycle is strictly one-way: configure, activate, stop. No
   transition returns to an earlier state, so a process gets exactly one
   loader instance and cannot reconfigure it. */
enum backend_state { UNCONFIGURED, CONFIGURED, READY, STOPPED };

_Static_assert(FB_MODULES == 64 &&
                   FB_MODULE_TAG == UINT64_C(0x474c000000000000) &&
                   FB_MODULE_MASK == UINT64_C(0xffff000000000000),
               "Zig registry handle ABI");
_Static_assert(GW_MODULE_STALE == -1 && GW_MODULE_LOADING == 1 &&
                   GW_MODULE_LIVE == 2 && GW_MODULE_CLOSING == 3,
               "Zig registry status ABI");
_Static_assert(GW_E_DUPLICATE == 4 && GW_E_CAPACITY == 5 && GW_E_BUSY == 9 &&
                   GW_LOADER_DIAGNOSTIC == 512,
               "Zig registry diagnostic ABI");
_Static_assert(GW_CLOSE_ALLOWED == 0 && GW_CLOSE_HELD == 1 &&
                   GW_CLOSE_WOULD_WAIT == 2,
               "Zig registry close decision ABI");

static struct gw_dlopen_config config;
static enum backend_state state;
/* Open transactions and synchronous close probes can use config even with
   an empty module table. The lock protects their admission against stop. */
static unsigned inflight_operations;
/* Handle of the most recent committed open; 0 until the first success. */
static uint64_t last_handle;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
/* Entirely bionic-owned; this condition variable never crosses the bridge. */
static pthread_cond_t quiescent = PTHREAD_COND_INITIALIZER;

/* A synchronous closer cannot hold its target, or wait while keeping
   another scope that a borrower might need to return. */
static int check_close_scopes(uint64_t id, struct gw_loader_error *error) {
  switch (gw_module_close_conflict(id)) {
    case GW_CLOSE_HELD:
      return gw_dlopen_fail(
          error, GW_E_BUSY,
          "Cannot close a module held by this thread's execution scope");
    case GW_CLOSE_WOULD_WAIT:
      return gw_dlopen_fail(
          error, GW_E_BUSY,
          "Cannot wait for module borrows while holding an execution scope");
    case GW_CLOSE_ALLOWED:
      return GW_OK;
  }
  __builtin_unreachable();
}

static void quarantine_locked(void) {
  gw_module_quarantine();
  pthread_cond_broadcast(&quiescent);
}

void gw_dlopen_quarantine(void) {
  pthread_mutex_lock(&lock);
  quarantine_locked();
  pthread_mutex_unlock(&lock);
}

void gw_loader_scope_drained(void) {
  pthread_mutex_lock(&lock);
  pthread_cond_broadcast(&quiescent);
  pthread_mutex_unlock(&lock);
}

static int quarantine_error(struct gw_loader_error *error) {
  return gw_dlopen_fail(error, GW_E_QUARANTINED,
                        "Guest bridge quarantined; discard process");
}

/* Called with lock held. FAILED may carry id 0 if reservation failed. */
static void observe(int event, uint64_t id, int32_t metadata) {
  if (config.observe) {
    config.observe(event, id, metadata, config.observer_context);
  }
}

/* Public error helper: stores the code plus a truncated message in the
   caller's diagnostic (NULL allowed) and always returns GW_ERROR. */
int gw_dlopen_fail(struct gw_loader_error *error, int code,
                   const char *message) {
  if (error) {
    error->code = code;
    snprintf(error->message, sizeof error->message, "%s", message);
  }

  return GW_ERROR;
}

/* Entry points zero the diagnostic up front so a success never inherits
   stale error text from an earlier failure. */
static void clear_error(struct gw_loader_error *error) {
  if (error) {
    memset(error, 0, sizeof *error);
  }
}

static int module_state(uint64_t id) {
  pthread_mutex_lock(&lock);
  int result = gw_module_state(id);
  pthread_mutex_unlock(&lock);

  return result;
}

/* Thread-safe read of the last committed handle. A snapshot only: it grants
   no borrow and pins no module. */
uint64_t gw_dlopen_last_handle(void) {
  pthread_mutex_lock(&lock);
  uint64_t id = last_handle;
  pthread_mutex_unlock(&lock);
  return id;
}

int gw_dlopen_enter(uint64_t id) {
  pthread_mutex_lock(&lock);
  int ok = !gw_module_is_quarantined() && state == READY && gw_module_pin(id);
  pthread_mutex_unlock(&lock);
  return ok;
}

void gw_dlopen_leave(uint64_t id) {
  pthread_mutex_lock(&lock);
  if (gw_module_unpin(id)) {
    pthread_cond_broadcast(&quiescent);
  }
  pthread_mutex_unlock(&lock);
}

/* Installs transport, image resolver and observer exactly once
   (UNCONFIGURED -> CONFIGURED); later attempts fail GW_E_BUSY. Every
   pointer and context word in *value must stay valid until stop succeeds. */
int gw_dlopen_configure(const struct gw_dlopen_config *value,
                        struct gw_loader_error *error) {
  clear_error(error);
  if (!value || !value->resolve_image || !value->transport.load ||
      !value->transport.find || !value->transport.close ||
      !value->transport.current_module) {
    return gw_dlopen_fail(error, GW_E_ARGUMENT,
                          "Incomplete Guest loader configuration");
  }

  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined()) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  if (state != UNCONFIGURED) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(
        error, GW_E_BUSY,
        "Guest loader already configured; runtime recreation unsupported");
  }

  config = *value;
  state = CONFIGURED;
  pthread_mutex_unlock(&lock);
  printf("LOADER_BACKEND configured=1 abi=%u\n", GW_DLOPEN_ABI_V1);
  return GW_OK;
}

/* CONFIGURED -> READY. Opens are refused until this point so the Guest
   runtime can finish booting before the first image is requested. */
int gw_dlopen_activate(struct gw_loader_error *error) {
  clear_error(error);
  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined()) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  if (state != CONFIGURED) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(error, GW_E_NOT_READY,
                          "Guest loader cannot activate in current state");
  }

  state = READY;
  pthread_mutex_unlock(&lock);
  printf("LOADER_BACKEND ready=1\n");
  return GW_OK;
}

/* Terminal transition to STOPPED, refused with GW_E_BUSY while any module
   is loading/live/closing or an open is in flight. The caller must drain
   borrows and close modules first; after GW_OK the config pointers are
   released. */
int gw_dlopen_stop(struct gw_loader_error *error) {
  clear_error(error);
  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined()) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  if (state != READY && state != CONFIGURED) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(error, GW_E_NOT_READY, "Guest loader is not running");
  }

  if (inflight_operations || gw_module_has_slots()) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(
        error, GW_E_BUSY,
        "Guest loader still has active modules or in-flight operations");
  }

  state = STOPPED;
  pthread_cond_broadcast(&quiescent);
  pthread_mutex_unlock(&lock);
  printf("LOADER_BACKEND stopped=1\n");
  return GW_OK;
}

/* Grants a slot and returns a fresh-generation handle in LOADING state.
   The image must already be an existing regular file; the same
   device/inode may not be active twice (GW_E_DUPLICATE); exhausted slots
   or generations give GW_E_CAPACITY. Refusal fills the error and returns
   0 without touching module state. */
static uint64_t reserve(const char *path, const char *image,
                        struct gw_loader_error *error) {
  struct stat st;
  if (stat(image, &st) || !S_ISREG(st.st_mode)) {
    gw_dlopen_fail(error, GW_E_IMAGE, "Guest image is not a regular file");
    return 0;
  }

  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined()) {
    pthread_mutex_unlock(&lock);
    quarantine_error(error);
    return 0;
  }

  uint64_t id = gw_module_reserve(st.st_dev, st.st_ino, path, error);
  pthread_mutex_unlock(&lock);
  return id;
}

/* With the module lock held, certify that a provisional image can be
   destroyed. Public admission has never opened and the owner has already
   dropped its initialization ticket. Waiting could deadlock on this thread. */
static int check_load_borrows(uint64_t id, struct gw_loader_error *error) {
  if (!gw_module_has_borrowers(id)) {
    return GW_OK;
  }

  quarantine_locked();
  return gw_dlopen_fail(error, GW_E_QUARANTINED,
                        "Guest initialization still borrowed; discard process");
}

int gw_dlopen_begin_load_rollback(uint64_t id, struct gw_loader_error *error) {
  if (!gw_module_take_initialization(id)) {
    return gw_dlopen_fail(error, GW_E_HANDLE,
                          "Guest rollback requires its initialization owner");
  }

  pthread_mutex_lock(&lock);
  int rc = gw_module_is_quarantined() ? quarantine_error(error)
                                      : check_load_borrows(id, error);
  pthread_mutex_unlock(&lock);
  return rc;
}

/* Publish a successful generation, or retire a drained provisional slot.
   A quarantined transport retains its slot and all uncertain resources. */
static int finish_load(uint64_t id, int accepted, int can_commit,
                       int32_t metadata, struct gw_dlopen_library *result,
                       struct gw_loader_error *error) {
  pthread_mutex_lock(&lock);
  if (!gw_module_is_quarantined() && accepted && !can_commit) {
    quarantine_locked();
    gw_dlopen_fail(error, GW_E_QUARANTINED,
                   "Guest load reported success after rollback");
  }

  if (gw_module_is_quarantined()) {
    if (error && error->message[0]) {
      error->code = GW_E_QUARANTINED;
    } else {
      quarantine_error(error);
    }
  } else if (check_load_borrows(id, error) == GW_OK) {
    gw_module_finish_load(id, accepted);
    if (accepted) {
      last_handle = id;
      observe(GW_DLOPEN_OPENED, id, metadata);
      result->handle = id;
      result->metadata = metadata;
      pthread_mutex_unlock(&lock);
      return GW_OK;
    }
  }

  observe(GW_DLOPEN_FAILED, id, 0);
  pthread_mutex_unlock(&lock);
  return GW_ERROR;
}

/* Full load transaction behind the vtable's open. AUTO (flags==0) first
   classifies the ELF: GW_PASS hands the path to the caller's platform
   loader, GW_ERROR is terminal and must not be retried there. Otherwise
   reserve, transport.load, then commit LIVE and publish the handle or roll
   the slot back. Quarantine retains uncertain resources and the LOADING slot
   without publishing a usable handle. */
static int loader_open(void *context, const char *path, uint32_t flags,
                       struct gw_dlopen_library *result,
                       struct gw_loader_error *error) {
  clear_error(error);
  if (result) {
    memset(result, 0, sizeof *result);
  }
  if (!path || !path[0] || strlen(path) >= GW_LOADER_PATH || !result ||
      (flags & ~GW_OPEN_GUEST)) {
    return gw_dlopen_fail(error, GW_E_ARGUMENT, "Invalid Guest open arguments");
  }
  if (!(flags & GW_OPEN_GUEST)) {
    enum gw_elf_kind kind = gw_elf_classify(path, error);
    if (kind == GW_ELF_ERROR) {
      return GW_ERROR;
    }
    if (kind == GW_ELF_UNMARKED) {
      return GW_PASS;
    }
  }

  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined()) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  if (state != READY) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(error, GW_E_NOT_READY, "Guest loader is not ready");
  }
  /* Registered only after READY was confirmed, so stop() cannot pass while
     this open is between classification and commit. */
  inflight_operations++;
  pthread_mutex_unlock(&lock);

  char image[GW_LOADER_PATH] = {0};
  uint64_t id = 0;
  int rc = GW_ERROR;

  if (config.resolve_image(context, path, image, error, config.image_context) !=
      GW_OK) {
    goto done;
  }
  if (!image[0] || !memchr(image, 0, sizeof image)) {
    gw_dlopen_fail(error, GW_E_IMAGE,
                   "Image resolver returned an invalid path");
    goto done;
  }
  id = reserve(path, image, error);
  if (!id) {
    pthread_mutex_lock(&lock);
    observe(GW_DLOPEN_FAILED, id, 0);
    pthread_mutex_unlock(&lock);
    goto done;
  }

  gw_module_begin_initialization(id);
  int32_t metadata = 0;
  int accepted =
      config.transport.load(context, id, image, &metadata, error) == GW_OK;
  int can_commit = gw_module_take_initialization(id);

  rc = finish_load(id, accepted, can_commit, metadata, result, error);
  if (rc == GW_OK) {
    printf("LOADER_BACKEND operation=open handle=%llx image=%s\n",
           (unsigned long long)id, image);
  }

done:
  pthread_mutex_lock(&lock);
  inflight_operations--;
  pthread_mutex_unlock(&lock);
  return rc;
}

/* Symbol resolution under a borrow, so the image cannot be unloaded behind
   an entry handed to the caller. Non-tag ids PASS (not ours to answer);
   ours-but-stale fails GW_E_HANDLE instead of passing through. */
static int loader_find(void *context, uint64_t id, const char *symbol,
                       const char *descriptor, void **entry,
                       struct gw_loader_error *error) {
  clear_error(error);
  if (entry) {
    *entry = NULL;
  }
  if (!gw_module_owns_handle(id)) {
    return GW_PASS;
  }

  if (gw_module_is_quarantined()) {
    return quarantine_error(error);
  }
  if (!symbol || !symbol[0] || !entry) {
    return gw_dlopen_fail(error, GW_E_ARGUMENT,
                          "Valid symbol and output are required");
  }
  if (strnlen(symbol, GW_LOADER_SYMBOL_CAPACITY) == GW_LOADER_SYMBOL_CAPACITY) {
    return gw_dlopen_fail(error, GW_E_CAPACITY,
                          "Guest symbol exceeds loader capacity");
  }
  if (!gw_dlopen_scope_enter(id)) {
    return gw_dlopen_fail(error, GW_E_HANDLE,
                          "Guest library handle is stale or closing");
  }

  int rc = config.transport.find(context, id, symbol, descriptor, entry, error);
  gw_dlopen_scope_leave(id);
  return rc;
}

/* Entered with the module lock held and returns with it held. The CLOSING
   slot pins the transport while its callback runs without the lock. */
static int drain_close(void *context, uint64_t id, int deferred,
                       struct gw_loader_error *error) {
  while (gw_module_has_borrowers(id) && !gw_module_is_quarantined()) {
    pthread_cond_wait(&quiescent, &lock);
  }
  if (gw_module_is_quarantined()) {
    return quarantine_error(error);
  }
  pthread_mutex_unlock(&lock);

  int rc = config.transport.close(context, id, error);
  pthread_mutex_lock(&lock);
  if (rc != GW_OK && deferred && !gw_module_is_quarantined()) {
    quarantine_locked();
  }

  if (gw_module_is_quarantined()) {
    rc = GW_ERROR;
    if (error && error->message[0]) {
      error->code = GW_E_QUARANTINED;
    } else {
      quarantine_error(error);
    }
  } else {
    gw_module_finish_close(id, rc == GW_OK);
    if (rc == GW_OK) {
      observe(GW_DLOPEN_CLOSED, id, 0);
    }
  }
  return rc;
}

int gw_dlopen_defer_close(uint64_t id, struct gw_loader_error *error) {
  clear_error(error);
  if (!gw_module_owns_handle(id)) {
    return GW_PASS;
  }

  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined() || state != READY ||
      gw_module_state(id) != GW_MODULE_LIVE) {
    int rc = gw_module_is_quarantined()
                 ? quarantine_error(error)
                 : gw_dlopen_fail(error, GW_E_HANDLE,
                                  "Guest handle is stale or closing");
    pthread_mutex_unlock(&lock);
    return rc;
  }

  gw_module_start_close(id, 1);
  pthread_cond_broadcast(&quiescent);
  pthread_mutex_unlock(&lock);
  return GW_OK;
}

int gw_dlopen_finish_close(void *context, uint64_t id,
                           struct gw_loader_error *error) {
  clear_error(error);
  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined() || !gw_module_claim_close(id)) {
    int rc =
        gw_module_is_quarantined()
            ? quarantine_error(error)
            : gw_dlopen_fail(error, GW_E_HANDLE, "Guest close is not pending");
    pthread_mutex_unlock(&lock);
    return rc;
  }

  int rc = drain_close(context, id, 1, error);
  pthread_mutex_unlock(&lock);
  return rc;
}

int gw_dlopen_wait_close(void *context, struct gw_loader_error *error) {
  clear_error(error);
  pthread_mutex_lock(&lock);
  while (!gw_module_is_quarantined() && state == READY) {
    uint64_t id = gw_module_claim_ready_close();
    if (id) {
      int rc = drain_close(context, id, 1, error);
      pthread_mutex_unlock(&lock);
      return rc;
    }
    pthread_cond_wait(&quiescent, &lock);
  }
  int rc = gw_module_is_quarantined() ? quarantine_error(error)
           : state == STOPPED         ? GW_PASS
                                      : gw_dlopen_fail(error, GW_E_NOT_READY,
                                                       "Guest loader is not ready");
  pthread_mutex_unlock(&lock);
  return rc;
}

/* Synchronous close retains the caller's scope checks and error recovery. */
static int loader_close(void *context, uint64_t id,
                        struct gw_loader_error *error) {
  clear_error(error);
  if (!gw_module_owns_handle(id)) {
    return GW_PASS;
  }

  pthread_mutex_lock(&lock);
  if (gw_module_is_quarantined()) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  if (state != READY || gw_module_state(id) != GW_MODULE_LIVE) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(error, GW_E_HANDLE,
                          "Guest library handle is stale or closing");
  }
  if (check_close_scopes(id, error) == GW_ERROR) {
    pthread_mutex_unlock(&lock);
    return GW_ERROR;
  }
  inflight_operations++;
  pthread_mutex_unlock(&lock);

  /* Probe without holding the lifecycle lock. Another close can remove
     the last image while this callback still uses config and context. */
  int self = config.transport.current_module(context) == id;

  pthread_mutex_lock(&lock);
  int rc = GW_ERROR;
  if (gw_module_is_quarantined()) {
    rc = quarantine_error(error);
  } else if (self) {
    rc = gw_dlopen_fail(error, GW_E_BUSY,
                        "Cannot unload a Guest image from its active callback");
  } else if (gw_module_state(id) != GW_MODULE_LIVE) {
    rc = gw_dlopen_fail(error, GW_E_HANDLE,
                        "Guest library handle is stale or closing");
  } else if (check_close_scopes(id, error) != GW_ERROR) {
    if (gw_module_start_close(id, 0)) {
      rc = drain_close(context, id, 0, error);
    } else {
      rc = gw_dlopen_fail(
          error, GW_E_BUSY,
          "Cannot wait for module borrows while holding an execution scope");
    }
  }

  inflight_operations--;
  pthread_mutex_unlock(&lock);
  return rc;
}
/* The v1 function table handed out by gw_dlopen_query. Handles crossing it
   are logical ids with generations, never raw dlopen pointers. */
static const struct gw_dlopen_api_v1 api = {
    GW_DLOPEN_ABI_V1,      sizeof api,  loader_open, loader_find, loader_close,
    gw_module_owns_handle, module_state};

/* ABI gate: the exact known version and a caller struct no larger than ours
   earn the static vtable; anything else gets NULL. Valid for the process
   lifetime. */
const struct gw_dlopen_api_v1 *gw_dlopen_query(uint32_t abi_version,
                                               size_t minimum_size) {
  return abi_version == GW_DLOPEN_ABI_V1 && minimum_size <= sizeof api ? &api
                                                                       : NULL;
}
