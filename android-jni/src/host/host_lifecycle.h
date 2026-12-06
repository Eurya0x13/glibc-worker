#ifndef GW_HOST_LIFECYCLE_H
#define GW_HOST_LIFECYCLE_H
#include <stdatomic.h>
#include <stdint.h>
#include "host_bridge.h"

struct gw_jni_vm_adapter_v1;

struct gw_host_claim_ops {
  void (*lock)(void);
  void (*unlock)(void);
  int (*quarantined)(void);
};

enum gw_host_start_claim {
  GW_HOST_CLAIMED,
  GW_HOST_CLAIM_REFUSED,
  GW_HOST_ADAPTER_MISSING,
};

enum gw_host_start_completion {
  GW_HOST_COMPLETE_START,
  GW_HOST_COMPLETE_READY
};

enum gw_host_loader_stop {
  GW_HOST_LOADER_STOPPED,
  GW_HOST_LOADER_BUSY,
  GW_HOST_LOADER_UNSAFE
};

struct gw_host_shutdown_ops {
  enum gw_host_loader_stop (*stop_loader)(void *);
  int (*restore_vm)(void *);
  int (*join_threads)(void *);
  void (*release)(void *);
  void (*quarantine)(void);
};

enum gw_host_slot_action {
  GW_HOST_SLOT_KEEP,
  GW_HOST_SLOT_ATTACH,
  GW_HOST_SLOT_REAP
};

#pragma GCC visibility push(hidden)
enum gw_host_state gw_host_lifecycle_phase(int quarantined);
int gw_host_lifecycle_register_adapter(const struct gw_jni_vm_adapter_v1 *,
                                       const struct gw_host_claim_ops *);
enum gw_host_start_claim gw_host_lifecycle_claim(
    int require_vm, const struct gw_jni_vm_adapter_v1 **,
    const struct gw_host_claim_ops *);
void gw_host_lifecycle_complete(enum gw_host_start_completion);
int gw_host_lifecycle_shutdown(void *, const struct gw_host_shutdown_ops *);

void *gw_host_slot_lookup(_Atomic(uintptr_t) *, void *(*allocate)(void),
                          void (*discard)(void *));
enum gw_host_slot_action gw_host_slot_action_for(_Atomic int *state,
                                                 const _Atomic int *origin,
                                                 const _Atomic int *host_done,
                                                 const _Atomic int *guest_done);
int gw_host_slot_idle(const _Atomic int *state, const _Atomic int *origin,
                      const _Atomic int *closing);
#pragma GCC visibility pop
#endif
