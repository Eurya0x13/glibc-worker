#ifndef GW_BORROWED_CARRIER_H
#define GW_BORROWED_CARRIER_H
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* One GNU owner per process. All strings are copied onto its initial stack.
 * The dynamically linked program runs under the paired GNU loader. The caller
 * supplies readiness signalling and keeps shared arguments alive until then.
 * Zero means the kernel created the owner, and *tid (if supplied) identifies
 * it. A prelaunch error permits retry. Concurrent launch returns EBUSY;
 * launch after success returns EALREADY. Use a deployed, trusted program and
 * dependency closure. GNU startup failure after clone can end the process.
 * The GNU runtime stays resident. */
struct gw_borrowed_owner_config {
  const char *loader_path, *library_path, *program_path;
  const char *const *arguments;
  size_t argument_count;
};

/* A zero-initialized lease owned by the GNU owner. The owner publishes the
 * completed lease to the waiting carrier and serializes admission and release.
 * Call enter/leave on that carrier, with its bionic TP still installed. Hold
 * the matching image references while any call, callback or signal can run. */
struct gw_borrowed_carrier {
  void *token, *storage;
  size_t size;
  uintptr_t tp, errno_offset;
  uint64_t ticket;
  int (*enter)(void *, uint64_t);
  int (*leave)(void *, uint64_t);
  int (*finish)(void *, uint64_t);
  int (*detach)(void *, uint64_t);
  int (*reap)(void *, uint64_t);
  uintptr_t (*self)(void);
  int *(*errno_slot)(void);
};

/* Temporary GNU-owner snapshot of the TLS modules in one loader epoch. */
struct gw_borrowed_tls_snapshot {
  size_t *ids;
  size_t count, capacity;
  int (*prepare)(uintptr_t, size_t);
  int (*check)(uintptr_t, size_t);
};

#ifdef __cplusplus
extern "C" {
#endif

/* Host SDK entrypoint; imports no JNI or VM-specific interfaces. */
int gw_borrowed_owner_start(const struct gw_borrowed_owner_config *,
                            pid_t *tid);

/* GNU-owner entrypoint. Compile the SDK's internal/borrowed-carrier-owner.c
 * with the GNU toolchain. Supply nonzero loader TLS module IDs and keep their
 * images mapped. Capacity exhaustion returns ENOSPC with an empty lease.
 * EOWNERDEAD retains storage when reclamation is uncertain. */
int gw_borrowed_carrier_admit(struct gw_borrowed_carrier *, uintptr_t physical,
                              int tid, const size_t *modules, size_t count,
                              size_t stack_size);

/* Refresh every loaded GNU TLS module on a quiescent carrier. The GNU owner
 * must exclude loader mutation until this call returns, and the embedder
 * must exclude Guest execution on the carrier for the same interval. */
int gw_borrowed_carrier_refresh(const struct gw_borrowed_carrier *,
                                uintptr_t physical);
/* Hold the same loader exclusion from collection through every application.
   Pass initialized only after a complete previous publication for the
   same lease. The GNU epoch check can then skip a redundant update. */
int gw_borrowed_tls_collect(struct gw_borrowed_tls_snapshot *);
int gw_borrowed_tls_apply(const struct gw_borrowed_tls_snapshot *,
                          const struct gw_borrowed_carrier *,
                          uintptr_t physical, int initialized);
void gw_borrowed_tls_dispose(struct gw_borrowed_tls_snapshot *);

/* Run destructors and withdraw the logical TP on its live Host thread. First
 * drain JNI calls, retire signal dispatch and withdraw JNI registrations. Busy
 * calls yield EBUSY. EOWNERDEAD requires retaining the lease and its images.
 * Providers without live detach return ENOTSUP before running destructors. */
int gw_borrowed_carrier_retire(const struct gw_borrowed_carrier *);

/* GNU-owner entrypoint. Call after the carrier acknowledges retirement, or
 * after its finish hook succeeds and the Host joins the thread. On success
 * the lease becomes empty and a new ticket may be admitted. EBUSY permits a
 * retry after quiescence; other failures leave storage pinned. */
int gw_borrowed_carrier_release(struct gw_borrowed_carrier *);

#ifdef __cplusplus
}
#endif
#endif
