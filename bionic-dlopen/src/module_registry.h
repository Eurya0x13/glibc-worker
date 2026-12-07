#ifndef GW_MODULE_REGISTRY_H
#define GW_MODULE_REGISTRY_H

#include "dlopen_backend.h"

enum gw_close_conflict {
  GW_CLOSE_ALLOWED,
  GW_CLOSE_HELD,
  GW_CLOSE_WOULD_WAIT,
};

/* Unless marked otherwise, the Host lifecycle mutex must be held. The Zig
 * registry owns all module slots. A handle can name a stale generation. */
uint64_t gw_module_reserve(uint64_t device, uint64_t inode,
                           const char *requested, struct gw_loader_error *);
int gw_module_owns_handle(uint64_t); /* Pure classification. */
int gw_module_has_slots(void);
int gw_module_state(uint64_t);
int gw_module_pin(uint64_t);
int gw_module_unpin(uint64_t); /* Returns whether to notify a closer. */
void gw_module_begin_initialization(uint64_t); /* Calling thread only. */
int gw_module_take_initialization(uint64_t);   /* Calling thread only. */
int gw_module_has_borrowers(uint64_t);
void gw_module_finish_load(uint64_t, int committed);
enum gw_close_conflict gw_module_close_conflict(uint64_t);
int gw_module_start_close(uint64_t, int deferred);
int gw_module_claim_close(uint64_t);
uint64_t gw_module_claim_ready_close(void);
void gw_module_finish_close(uint64_t, int closed);
int gw_module_is_quarantined(void); /* Atomic snapshot. */
void gw_module_quarantine(void);
void gw_module_release_thread(void *);

/* Called by Zig only when a scope returns the final closed borrow. */
__attribute__((visibility("hidden"))) void gw_loader_scope_drained(void);
__attribute__((visibility("hidden"))) void gw_loader_register_thread_cleanup(
    void *);
__attribute__((visibility("hidden"))) void *gw_loader_alloc_thread_node(
    size_t alignment, size_t size);

#endif
