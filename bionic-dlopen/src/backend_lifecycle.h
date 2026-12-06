#ifndef GW_BACKEND_LIFECYCLE_H
#define GW_BACKEND_LIFECYCLE_H

#include <stdint.h>

enum gw_backend_result {
  GW_BACKEND_ADMITTED,
  GW_BACKEND_QUARANTINED,
  GW_BACKEND_NOT_READY,
  GW_BACKEND_BUSY,
  GW_BACKEND_STALE,
  GW_BACKEND_SCOPE_HELD,
  GW_BACKEND_SCOPE_WOULD_WAIT,
  GW_BACKEND_SELF_ACTIVE,
  GW_BACKEND_STOPPED,
};

/* Called under the existing module mutex. ADMITTED from begin_open or
   begin_close_probe grants one operation which must end under the mutex. */
#pragma GCC visibility push(hidden)
enum gw_backend_result gw_backend_configure(void);
enum gw_backend_result gw_backend_activate(void);
enum gw_backend_result gw_backend_stop(void);
int gw_backend_pin(uint64_t);
enum gw_backend_result gw_backend_begin_open(void);
enum gw_backend_result gw_backend_allow_deferred_close(uint64_t);
enum gw_backend_result gw_backend_begin_close_probe(uint64_t);
enum gw_backend_result gw_backend_finish_close_probe(uint64_t, int self);
enum gw_backend_result gw_backend_wait_close_status(void);
void gw_backend_end_operation(void);
void gw_backend_record_commit(uint64_t);
uint64_t gw_backend_last_handle(void);
#pragma GCC visibility pop

#endif
