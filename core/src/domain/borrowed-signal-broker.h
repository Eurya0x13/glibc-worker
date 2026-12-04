#ifndef GW_BORROWED_SIGNAL_BROKER_H
#define GW_BORROWED_SIGNAL_BROKER_H
#include "context-events.h"
#include <signal.h>
#include <stdint.h>

struct gw_signal_delivery;
struct gw_signal_target;

struct gw_borrowed_signal_endpoint {
  uintptr_t physical;
  void *token;
  uint64_t ticket;
  int tid;
  int (*enter)(void *, uint64_t);
  int (*leave)(void *, uint64_t);
  void *context;
  void (*interrupt)(void *, void *);
  int (*accept)(void *, const struct gw_signal_delivery *);
  void (*failed)(void *, int);
};

/* The GNU owner leases an unused realtime signal and owns the broker. The
 * startup hooks are installed for the lifetime of this GNU runtime. */
int gw_borrowed_signals_start(int notification, uint64_t legacy_signals);
int gw_borrowed_signals_stop(void);

int gw_borrowed_worker_signal_prepare(void *, uint64_t,
                                      struct gw_signal_target **);
void gw_borrowed_worker_signal_complete(struct gw_signal_target *, int);
void gw_borrowed_worker_signal_enter(struct gw_signal_target *);
void gw_borrowed_worker_signal_leave(struct gw_signal_target *);

int gw_borrowed_signal_open(const struct gw_borrowed_signal_endpoint *,
                            int notification, uint64_t legacy_signals);
/* Close after the carrier has drained callbacks and unbound its logical mask.
 */
int gw_borrowed_signal_close(void);
int gw_borrowed_signal_has_mask_binding(void);
int gw_borrowed_signal_bind(void);
int gw_borrowed_signal_unbind(void);
int gw_borrowed_signal_in_handler(void);
int gw_borrowed_signal_check_context(enum gw_context_operation, ucontext_t *,
                                     const ucontext_t *, const uint64_t *);
const stack_t *gw_borrowed_signal_stack(void);
struct gw_signal_target *gw_borrowed_signal_target(void);

/* Scoped faults edit the original frame. The Host owns the VM signal route
 * and must retire that route before closing the Guest dispatch. */
int gw_borrowed_signal_fault_open(const struct gw_borrowed_signal_endpoint *,
                                  int, const struct sigaction *);
int gw_borrowed_signal_fault_dispatch(int, void *, void *);
int gw_borrowed_signal_fault_close(void);
#endif
