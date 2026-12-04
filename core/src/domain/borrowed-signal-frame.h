#ifndef GW_BORROWED_SIGNAL_FRAME_H
#define GW_BORROWED_SIGNAL_FRAME_H
#include <signal.h>
#include <stddef.h>
#include <ucontext.h>

struct gw_signal_stack_storage {
  void *mapping;
  size_t size;
  stack_t stack;
};

/* Allocate a guarded stack in the owning domain. Release after its signal
 * entrypoints are retired and all selected frames have returned. */
int gw_signal_stack_allocate(struct gw_signal_stack_storage *);
int gw_signal_stack_release(struct gw_signal_stack_storage *);

#if defined(__aarch64__)
/* Make an inspectable Guest frame with no pointer into the kernel's nested
 * extension data. The native frame remains owned by the interrupted Host. */
void gw_arm64_signal_snapshot(ucontext_t *, const ucontext_t *);
#endif
#endif
