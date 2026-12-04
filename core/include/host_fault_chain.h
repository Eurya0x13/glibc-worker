#ifndef GW_HOST_FAULT_CHAIN_H
#define GW_HOST_FAULT_CHAIN_H

#include <signal.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gw_host_fault_route;

/* Return nonzero after handling the original native frame. Otherwise the
 * adapter invokes the preceding Host action. The callback may only return
 * normally. In-flight native context transfers require a separate adapter. */
typedef int (*gw_host_fault_dispatch)(int, siginfo_t *, void *, void *);

struct gw_host_fault_route_config {
  uintptr_t begin, end; /* Half-open range of Guest executable instructions. */
  gw_host_fault_dispatch dispatch;
  void *context;
};

/* Serialized Host startup, before HotSpot starts and before Guest runs.
 * Call once per managed synchronous fault. ART's existing outer action is
 * retained when sigaction exposes a different chained action. Coordinate
 * native registrations with the launcher. One-shot predecessors are
 * unsupported. The entry and the preceding Host action's image must
 * remain mapped for the process lifetime. */
int gw_host_fault_chain_install(int number);

/* Publish a route for the calling carrier's current TID and Host thread
 * pointer. This establishes address and lifetime admission, not an owning
 * Guest TLS setup. Each carrier has at most one route per signal. Hold the
 * module and carrier state until retire succeeds. A carrier must revoke
 * its routes before exit or reuse. */
int gw_host_fault_chain_publish(int number,
                                const struct gw_host_fault_route_config *,
                                struct gw_host_fault_route **);

/* First revoke future dispatch, then attempt to release this route.
 * EBUSY means the callback or a selector can still hold it. Retry in normal
 * Host code, with the same handle and its dependencies still live. ENOMEM
 * leaves the route published. A successful call consumes the handle.
 * Serialize retirement of each handle. */
int gw_host_fault_chain_retire(struct gw_host_fault_route *);

/* Terminal close after every route has retired. If the adapter is still the
 * visible action, restore its predecessor. Otherwise leave the outer owner's
 * choice intact and keep the resident fallback callable by a former owner.
 * Set *retained when the visible action belongs to another owner. Keep the
 * chain installed across Guest sessions that reuse the same Host process. */
int gw_host_fault_chain_close(int number, int *retained);

#ifdef __cplusplus
}
#endif
#endif
