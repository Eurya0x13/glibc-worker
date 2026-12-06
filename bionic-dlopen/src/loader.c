/* Host-side loader state machine: logical module handles, borrow accounting
   and load/close transactions. Real GNU work happens in the caller's
   transport on the Guest side; this layer owns no VM and pumps no JNI. */
#define _GNU_SOURCE
#include "dlopen_backend.h"
#include "elf_route.h"
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>

/* Backend lifecycle is strictly one-way: configure, activate, stop. No
   transition returns to an earlier state, so a process gets exactly one
   loader instance and cannot reconfigure it. */
enum backend_state { UNCONFIGURED, CONFIGURED, READY, STOPPED };

enum deferred_close { CLOSE_NONE, CLOSE_QUEUED, CLOSE_EXECUTING };

#define MODULE_ADMIT UINT64_C(0x80000000)
#define MODULE_BORROWS (MODULE_ADMIT - 1)

/* One fixed-slot record. state==0 marks the slot free; generation is bumped
   on reuse, so handles issued by a previous tenant stay invalid. device and
   inode pin the image file against a second concurrent load; requested
   keeps the caller's original name for diagnostics. */
struct module {
  uint64_t id;
  unsigned generation;
  int state, pins;
  /* One CAS validates the generation, tests admission and acquires a borrow. */
  _Atomic uint64_t lifetime;
  enum deferred_close deferred_close;
  dev_t device;
  ino_t inode;
  char requested[GW_LOADER_PATH];
};
/* Capacity is a hard 64 slots; exhaustion fails with GW_E_CAPACITY rather
   than queueing or evicting. */
static struct module modules[FB_MODULES];
static struct gw_dlopen_config config;
static enum backend_state state;
/* Open transactions and synchronous close probes can use config even with
   an empty module table. The lock protects their admission against stop. */
static unsigned inflight_operations;
static unsigned retire_cursor;
static _Atomic int quarantined;
/* Handle of the most recent committed open; 0 until the first success. */
static uint64_t last_handle;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
/* Entirely bionic-owned; this condition variable never crosses the bridge. */
static pthread_cond_t quiescent = PTHREAD_COND_INITIALIZER;

/* Executing scopes belong to the calling Host thread. Module slots are fixed
   at 64; per-slot counts record every held ancestor and recursive occurrence
   without allocating or imposing another call-depth limit. General pins may
   move between threads and deliberately do not participate in this record. */
static _Thread_local struct {
  uint64_t id;
  unsigned count;
} scopes[FB_MODULES];

/* A provisional image may be used only by the thread running its load
   callback. One ticket per slot also permits nested loads on that thread. */
static _Thread_local uint64_t initializing[FB_MODULES];

/* True when this thread holds at least one executing scope on the exact
   id; a retired generation of the same slot never counts. Reads only the
   thread-local scope table, so it needs no module lock. */
static int scope_held(uint64_t id) {
  int index = fb_module_index(id);
  return index >= 0 && scopes[index].id == id && scopes[index].count;
}

static uint64_t module_borrows(const struct module *m) {
  return atomic_load_explicit(&m->lifetime, memory_order_acquire) &
         MODULE_BORROWS;
}

static int borrow_module(struct module *m, uint64_t generation,
                         uint64_t initialization_id) {
  uint64_t word = atomic_load_explicit(&m->lifetime, memory_order_relaxed);
  do {
    if (word >> 32 != generation ||
        (!(word & MODULE_ADMIT) &&
         (!initialization_id ||
          initializing[m - modules] != initialization_id)) ||
        (word & MODULE_BORROWS) == MODULE_BORROWS) {
      return 0;
    }
  } while (!atomic_compare_exchange_weak_explicit(&m->lifetime, &word, word + 1,
                                                  memory_order_acquire,
                                                  memory_order_relaxed));
  return 1;
}

/* Only a closing module's last borrower has to notify its waiter. */
static int release_module(struct module *m) {
  uint64_t word =
      atomic_fetch_sub_explicit(&m->lifetime, 1, memory_order_release);
  return (uint32_t)word == 1;
}

/* Called with lock held. A thread holding an execution scope may close
   another module only if it can atomically shut admission without waiting. */
static int stop_admission(struct module *m, int can_wait) {
  uint64_t word = atomic_load_explicit(&m->lifetime, memory_order_acquire);
  do {
    if (!can_wait && (word & MODULE_BORROWS)) {
      return 0;
    }
  } while (!atomic_compare_exchange_weak_explicit(
      &m->lifetime, &word, word & ~MODULE_ADMIT, memory_order_acq_rel,
      memory_order_acquire));
  return 1;
}

static int any_scope_held(void) {
  for (unsigned i = 0; i < FB_MODULES; i++) {
    if (scopes[i].count) {
      return 1;
    }
  }
  return 0;
}

/* Called with lock held, before entering CLOSING. A thread may not wait
   for another module's borrowers while retaining executing scopes of its
   own: those scopes can be what the other borrowers need to finish. Scan
   only on close; scope enter/leave needs no additional hot-path tracking. */
static int check_close_scopes(const struct module *m,
                              struct gw_loader_error *error) {
  if (scope_held(m->id)) {
    return gw_dlopen_fail(
        error, GW_E_BUSY,
        "Cannot close a module held by this thread's execution scope");
  }

  if (module_borrows(m) && any_scope_held()) {
    return gw_dlopen_fail(
        error, GW_E_BUSY,
        "Cannot wait for module borrows while holding an execution scope");
  }
  return GW_OK;
}

void gw_dlopen_quarantine(void) {
  pthread_mutex_lock(&lock);
  atomic_store_explicit(&quarantined, 1, memory_order_release);
  pthread_cond_broadcast(&quiescent);
  pthread_mutex_unlock(&lock);
}

int gw_dlopen_is_quarantined(void) {
  return atomic_load_explicit(&quarantined, memory_order_acquire);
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

/* True for any tag-shaped id, including generations retired after slot
   reuse. Retired handles must still be claimed here so a Guest id can
   never leak to the platform loader as an unknown value. */
static int owns_handle(uint64_t id) {
  return fb_module_index(id) >= 0;
}

/* Slot lookup honoring generation: NULL when the slot is free or now owned
   by a newer handle. Callers must hold the module lock. */
static struct module *get_module(uint64_t id) {
  int n = fb_module_index(id);
  return n >= 0 && modules[n].state && modules[n].id == id ? &modules[n] : NULL;
}

/* Locked snapshot exported through the vtable. Unknown and retired ids
   report GW_MODULE_STALE; LOADING, LIVE and CLOSING expose the module
   state machine as stored. */
static int module_state(uint64_t id) {
  pthread_mutex_lock(&lock);
  struct module *m = get_module(id);
  int result = m ? m->state : GW_MODULE_STALE;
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

/* Takes one transferable borrow on a LIVE module while the backend is READY.
   Returns 0 without side effects when refused, so a failed enter must not
   be paired with leave. */
int gw_dlopen_enter(uint64_t id) {
  pthread_mutex_lock(&lock);
  struct module *m = get_module(id);
  int ok =
      !quarantined && state == READY && m && borrow_module(m, m->generation, 0);

  if (ok) {
    m->pins++;
  }
  pthread_mutex_unlock(&lock);
  return ok;
}

/* Releases one borrow. The final leave of a CLOSING module wakes the closer
   thread; leaves on stale or unborrowed ids are ignored, not counted. */
void gw_dlopen_leave(uint64_t id) {
  pthread_mutex_lock(&lock);
  struct module *m = get_module(id);
  if (m && m->pins > 0) {
    m->pins--;
    if (release_module(m)) {
      pthread_cond_broadcast(&quiescent);
    }
  }
  pthread_mutex_unlock(&lock);
}

/* Takes one executing-scope borrow on a LIVE module or on this thread's
   own provisional module and records it on the calling thread, stacking
   recursive and ancestor entries into one per-slot count. Unlike a plain
   enter the borrow is thread-bound - it cannot be released on or moved to
   another thread - and the live record pins the module's slot against a
   later generation. Returns 0 without side effects when refused, so a
   failed enter must not be paired with leave. */
int gw_dlopen_scope_enter(uint64_t id) {
  int index = fb_module_index(id);
  uint64_t generation = (uint32_t)(id >> 8);
  if (index < 0 ||
      id != (FB_MODULE_TAG | (generation << 8) | (unsigned)(index + 1)) ||
      (scopes[index].count && scopes[index].id != id) ||
      gw_dlopen_is_quarantined() ||
      !borrow_module(&modules[index], generation, id)) {
    return 0;
  }

  scopes[index].id = id;
  scopes[index].count++;
  if (gw_dlopen_is_quarantined()) {
    gw_dlopen_scope_leave(id);
    return 0;
  }
  return 1;
}

/* Releases one executing scope on the calling thread. A stale, unheld or
   foreign-thread id returns 0 without consuming another thread's scope or
   a transferable pin; only this thread's own record is decremented. The
   final release of a CLOSING module wakes the closer thread, exactly as
   the final plain leave does. */
int gw_dlopen_scope_leave(uint64_t id) {
  if (!scope_held(id)) {
    return 0;
  }

  int index = fb_module_index(id);
  if (!--scopes[index].count) {
    scopes[index].id = 0;
  }
  if (release_module(&modules[index])) {
    pthread_mutex_lock(&lock);
    pthread_cond_broadcast(&quiescent);
    pthread_mutex_unlock(&lock);
  }
  return 1;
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
  if (quarantined) {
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
  if (quarantined) {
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
  if (quarantined) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  if (state != READY && state != CONFIGURED) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(error, GW_E_NOT_READY, "Guest loader is not running");
  }

  int busy = inflight_operations != 0;
  for (int i = 0; i < FB_MODULES; i++) {
    if (modules[i].state) {
      busy = 1;
    }
  }
  if (busy) {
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
  if (quarantined) {
    pthread_mutex_unlock(&lock);
    quarantine_error(error);
    return 0;
  }

  for (int i = 0; i < FB_MODULES; i++) {
    if (modules[i].state && modules[i].device == st.st_dev &&
        modules[i].inode == st.st_ino) {
      if (error) {
        if (modules[i].deferred_close != CLOSE_NONE) {
          gw_dlopen_fail(error, GW_E_BUSY, "Guest image is still unloading");
        } else {
          error->code = GW_E_DUPLICATE;
          snprintf(
              error->message, sizeof error->message,
              "Installed Guest image already owned by another load: %.180s",
              modules[i].requested);
        }
      }
      pthread_mutex_unlock(&lock);
      return 0;
    }
  }

  uint64_t id = 0;
  for (int i = 0; i < FB_MODULES; i++) {
    if (!modules[i].state && modules[i].generation < UINT_MAX) {
      struct module *m = &modules[i];
      m->generation++;
      id = FB_MODULE_TAG | ((uint64_t)m->generation << 8) | (unsigned)(i + 1);
      m->id = id;
      m->state = GW_MODULE_LOADING;
      m->pins = 0;
      m->device = st.st_dev;
      m->inode = st.st_ino;
      snprintf(m->requested, sizeof m->requested, "%s", path);
      atomic_store_explicit(&m->lifetime, (uint64_t)m->generation << 32,
                            memory_order_release);
      break;
    }
  }

  pthread_mutex_unlock(&lock);
  if (!id) {
    gw_dlopen_fail(error, GW_E_CAPACITY, "Guest library table exhausted");
  }
  return id;
}

/* With the module lock held, certify that a provisional image can be
   destroyed. Public admission has never opened and the owner has already
   dropped its initialization ticket. Waiting could deadlock on this thread. */
static int check_load_borrows(struct module *m, struct gw_loader_error *error) {
  if (!module_borrows(m)) {
    return GW_OK;
  }

  atomic_store_explicit(&quarantined, 1, memory_order_release);
  pthread_cond_broadcast(&quiescent);
  return gw_dlopen_fail(error, GW_E_QUARANTINED,
                        "Guest initialization still borrowed; discard process");
}

int gw_dlopen_begin_load_rollback(uint64_t id, struct gw_loader_error *error) {
  int index = fb_module_index(id);
  if (index < 0 || initializing[index] != id) {
    return gw_dlopen_fail(error, GW_E_HANDLE,
                          "Guest rollback requires its initialization owner");
  }

  initializing[index] = 0;
  pthread_mutex_lock(&lock);
  int rc = quarantined ? quarantine_error(error)
                       : check_load_borrows(&modules[index], error);
  pthread_mutex_unlock(&lock);
  return rc;
}

/* Publish a successful generation, or retire a drained provisional slot.
   A quarantined transport retains its slot and all uncertain resources. */
static int finish_load(uint64_t id, int accepted, int can_commit,
                       int32_t metadata, struct gw_dlopen_library *result,
                       struct gw_loader_error *error) {
  pthread_mutex_lock(&lock);
  struct module *m = get_module(id);
  if (!quarantined && accepted && !can_commit) {
    atomic_store_explicit(&quarantined, 1, memory_order_release);
    pthread_cond_broadcast(&quiescent);
    gw_dlopen_fail(error, GW_E_QUARANTINED,
                   "Guest load reported success after rollback");
  }

  if (quarantined) {
    if (error && error->message[0]) {
      error->code = GW_E_QUARANTINED;
    } else {
      quarantine_error(error);
    }
  } else if (check_load_borrows(m, error) == GW_OK) {
    if (accepted) {
      m->state = GW_MODULE_LIVE;
      last_handle = id;
      atomic_fetch_or_explicit(&m->lifetime, MODULE_ADMIT,
                               memory_order_release);
      observe(GW_DLOPEN_OPENED, id, metadata);
      result->handle = id;
      result->metadata = metadata;
      pthread_mutex_unlock(&lock);
      return GW_OK;
    }

    m->state = 0;
    m->id = 0;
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
  if (quarantined) {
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

  int index = fb_module_index(id);
  initializing[index] = id;
  int32_t metadata = 0;
  int accepted =
      config.transport.load(context, id, image, &metadata, error) == GW_OK;
  int can_commit = initializing[index] == id;
  initializing[index] = 0;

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
  if (!owns_handle(id)) {
    return GW_PASS;
  }

  if (gw_dlopen_is_quarantined()) {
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
static int drain_close(void *context, struct module *m, int deferred,
                       struct gw_loader_error *error) {
  uint64_t id = m->id;
  while (module_borrows(m) && !quarantined) {
    pthread_cond_wait(&quiescent, &lock);
  }
  if (quarantined) {
    return quarantine_error(error);
  }
  pthread_mutex_unlock(&lock);

  int rc = config.transport.close(context, id, error);
  pthread_mutex_lock(&lock);
  if (rc != GW_OK && deferred && !quarantined) {
    atomic_store_explicit(&quarantined, 1, memory_order_release);
    pthread_cond_broadcast(&quiescent);
  }

  if (quarantined) {
    rc = GW_ERROR;
    if (error && error->message[0]) {
      error->code = GW_E_QUARANTINED;
    } else {
      quarantine_error(error);
    }
  } else if (rc == GW_OK) {
    m->state = 0;
    m->id = 0;
    m->deferred_close = CLOSE_NONE;
    observe(GW_DLOPEN_CLOSED, id, 0);
  } else {
    m->state = GW_MODULE_LIVE;
    atomic_fetch_or_explicit(&m->lifetime, MODULE_ADMIT, memory_order_release);
  }
  return rc;
}

int gw_dlopen_defer_close(uint64_t id, struct gw_loader_error *error) {
  clear_error(error);
  if (!owns_handle(id)) {
    return GW_PASS;
  }

  pthread_mutex_lock(&lock);
  struct module *m = get_module(id);
  if (quarantined || state != READY || !m || m->state != GW_MODULE_LIVE) {
    int rc = quarantined ? quarantine_error(error)
                         : gw_dlopen_fail(error, GW_E_HANDLE,
                                          "Guest handle is stale or closing");
    pthread_mutex_unlock(&lock);
    return rc;
  }

  stop_admission(m, 1);
  m->state = GW_MODULE_CLOSING;
  m->deferred_close = CLOSE_QUEUED;
  pthread_cond_broadcast(&quiescent);
  pthread_mutex_unlock(&lock);
  return GW_OK;
}

int gw_dlopen_finish_close(void *context, uint64_t id,
                           struct gw_loader_error *error) {
  clear_error(error);
  pthread_mutex_lock(&lock);
  struct module *m = get_module(id);
  if (quarantined || !m || m->deferred_close != CLOSE_QUEUED) {
    int rc = quarantined ? quarantine_error(error)
                         : gw_dlopen_fail(error, GW_E_HANDLE,
                                          "Guest close is not pending");
    pthread_mutex_unlock(&lock);
    return rc;
  }

  m->deferred_close = CLOSE_EXECUTING;
  int rc = drain_close(context, m, 1, error);
  pthread_mutex_unlock(&lock);
  return rc;
}

int gw_dlopen_wait_close(void *context, struct gw_loader_error *error) {
  clear_error(error);
  pthread_mutex_lock(&lock);
  while (!quarantined && state == READY) {
    for (unsigned n = 0; n < FB_MODULES; n++) {
      unsigned index = (retire_cursor + n) % FB_MODULES;
      struct module *m = &modules[index];
      if (m->deferred_close == CLOSE_QUEUED && !module_borrows(m)) {
        retire_cursor = (index + 1) % FB_MODULES;
        m->deferred_close = CLOSE_EXECUTING;
        int rc = drain_close(context, m, 1, error);
        pthread_mutex_unlock(&lock);
        return rc;
      }
    }
    pthread_cond_wait(&quiescent, &lock);
  }
  int rc = quarantined        ? quarantine_error(error)
           : state == STOPPED ? GW_PASS
                              : gw_dlopen_fail(error, GW_E_NOT_READY,
                                               "Guest loader is not ready");
  pthread_mutex_unlock(&lock);
  return rc;
}

/* Synchronous close retains the caller's scope checks and error recovery. */
static int loader_close(void *context, uint64_t id,
                        struct gw_loader_error *error) {
  clear_error(error);
  if (!owns_handle(id)) {
    return GW_PASS;
  }

  pthread_mutex_lock(&lock);
  if (quarantined) {
    pthread_mutex_unlock(&lock);
    return quarantine_error(error);
  }

  struct module *m = get_module(id);
  if (state != READY || !m || m->state != GW_MODULE_LIVE) {
    pthread_mutex_unlock(&lock);
    return gw_dlopen_fail(error, GW_E_HANDLE,
                          "Guest library handle is stale or closing");
  }
  if (check_close_scopes(m, error) == GW_ERROR) {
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
  m = get_module(id);
  if (quarantined) {
    rc = quarantine_error(error);
  } else if (self) {
    rc = gw_dlopen_fail(error, GW_E_BUSY,
                        "Cannot unload a Guest image from its active callback");
  } else if (!m || m->state != GW_MODULE_LIVE) {
    rc = gw_dlopen_fail(error, GW_E_HANDLE,
                        "Guest library handle is stale or closing");
  } else if (check_close_scopes(m, error) != GW_ERROR) {
    if (stop_admission(m, !any_scope_held())) {
      m->state = GW_MODULE_CLOSING;
      rc = drain_close(context, m, 0, error);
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
    GW_DLOPEN_ABI_V1, sizeof api,  loader_open, loader_find,
    loader_close,     owns_handle, module_state};

/* ABI gate: the exact known version and a caller struct no larger than ours
   earn the static vtable; anything else gets NULL. Valid for the process
   lifetime. */
const struct gw_dlopen_api_v1 *gw_dlopen_query(uint32_t abi_version,
                                               size_t minimum_size) {
  return abi_version == GW_DLOPEN_ABI_V1 && minimum_size <= sizeof api ? &api
                                                                       : NULL;
}
