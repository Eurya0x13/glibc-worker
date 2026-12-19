#define _GNU_SOURCE
#include "guest-fd-lease-internal.h"
#include "guest-epoll.h"
#include "guest-signalfd.h"
#include "nonlocal-mask.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>

static __thread struct gw_guest_fd_lease *native_loans;
#ifdef GW_BORROWED_CARRIER
extern struct gw_guest_fd_lease **gw_borrowed_fd_lease_slot(void);
#endif
extern const void *gw_guest_fd_scope(void) __attribute__((weak));

static struct gw_guest_fd_lease **lease_slot(void) {
#ifdef GW_BORROWED_CARRIER
  struct gw_guest_fd_lease **borrowed = gw_borrowed_fd_lease_slot();
  if (borrowed) {
    return borrowed;
  }
#endif
  return &native_loans;
}

static const void *lease_scope(void) {
  return gw_guest_fd_scope ? gw_guest_fd_scope() : NULL;
}

/* Lease lists belong to this adapter (native TLS or the borrowed carrier).
 * Keep a few page-sized allocations in the same image, never in a thread's
 * stack or TLS: abandonment and reentrant callbacks can outlive a frame.
 * A full pool falls through to mmap without waiting for another thread. */
enum { slot_bytes = 4096, slots = 4 };

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal-safe lease allocation");
static atomic_uint occupied;
static _Alignas(64) unsigned char pages[slots][slot_bytes];

static int allocate(size_t bytes, void **out) {
  if (bytes == slot_bytes) {
    unsigned used = atomic_load_explicit(&occupied, memory_order_relaxed);
    for (unsigned i = 0; i < slots; ++i) {
      unsigned bit = 1u << i;
      if (!(used & bit) &&
          !(atomic_fetch_or_explicit(&occupied, bit, memory_order_acquire) &
            bit)) {
        *out = pages[i];
        return 0;
      }
    }
  }
  void *mapping = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    return -errno;
  }

  *out = mapping;
  return 0;
}

static void unmap(void *memory, size_t bytes) {
  uintptr_t offset = (uintptr_t)memory - (uintptr_t)pages;
  if (bytes == slot_bytes && offset < sizeof pages) {
    /* Restore anonymous mapping contents before making this slot available. */
    memset(memory, 0, slot_bytes);
    atomic_fetch_and_explicit(&occupied, ~(1u << (offset / slot_bytes)),
                              memory_order_release);
    return;
  }
  munmap(memory, bytes);
}

static int duplicate(int fd) {
  int copy = syscall(SYS_fcntl, fd, F_DUPFD_CLOEXEC, 0);
  return copy < 0 ? -errno : copy;
}

static void close_owned(struct gw_guest_fd_lease *loan) {
  gw_guest_fds_lock();
  syscall(SYS_close, loan->fd);
  int retired = gw_guest_signalfd_reap();
  retired |= gw_guest_epoll_reap();
  if (retired) {
    gw_signal_targets_wake_waiters(loan->target->registry);
  }
  gw_guest_fds_unlock();
}

static const struct gw_fd_lease_ops lease_ops = {
    .allocate = allocate,
    .unmap = unmap,
    .duplicate = duplicate,
    .scope = lease_scope,
    .disarm = gw_signal_target_poll_disarm,
    .close_owned = close_owned};

int gw_guest_fd_lease_open(struct gw_guest_fd_lease **out,
                           struct gw_signal_target *target, int fd,
                           uintptr_t stack) {
  return gw_fd_lease_create(lease_slot(), out, target, fd, stack, &lease_ops);
}

void *gw_guest_fd_lease_reserve(struct gw_guest_fd_lease *loan, size_t bytes) {
  return gw_fd_lease_grow(loan, bytes, &lease_ops);
}

int gw_guest_fd_lease_poll(struct gw_guest_fd_lease *loan, int fd,
                           uint32_t sequence, struct timespec *timeout,
                           gw_libc_poll_wait poll) {
  struct gw_signal_target *target = loan->target;
  int wake;
  struct gw_signal_poll_sample sample;
  uint64_t physical = gw_nonlocal_mask_block();
  int error = gw_signal_target_poll_arm(target, &sample, &wake);
  loan->subscribed = !error;
  gw_nonlocal_mask_restore(physical);
  if (error) {
    return -error;
  }

  int result = 0;
  if (atomic_load_explicit(&target->registry->wait_sequence,
                           memory_order_acquire) == sequence) {
    struct pollfd fds[] = {{.fd = fd, .events = POLLIN},
                           {.fd = wake, .events = POLLIN}};
    result = poll(fds, 2, timeout, NULL);
    result = result < 0 ? -errno : result ? 0 : -ETIMEDOUT;
  }

  physical = gw_nonlocal_mask_block();
  gw_signal_target_poll_disarm(target);
  loan->subscribed = 0;
  gw_nonlocal_mask_restore(physical);
  return result;
}

void gw_guest_fd_lease_drop(struct gw_guest_fd_lease **out) {
  if (!*out) {
    return;
  }

  int saved = errno;
  uint64_t physical = gw_nonlocal_mask_block();
  gw_fd_lease_detach(lease_slot(), out, &lease_ops);
  errno = saved;
  gw_nonlocal_mask_restore(physical);
}

static void reclaim_leases(enum gw_fd_lease_selection selection,
                           const void *scope_or_target, uintptr_t destination,
                           uintptr_t origin, size_t size) {
  if (selection != GW_FD_LEASE_TARGET && !*lease_slot()) {
    return;
  }

  int saved = errno;
  uint64_t physical = gw_nonlocal_mask_block();
  if (selection == GW_FD_LEASE_UNWIND || selection == GW_FD_LEASE_CONTEXT) {
    scope_or_target = lease_scope();
  }
  gw_fd_lease_reclaim(lease_slot(), selection, scope_or_target, destination,
                      origin, size, &lease_ops);
  errno = saved;
  gw_nonlocal_mask_restore(physical);
}

void gw_guest_fd_lease_unwind(uintptr_t destination, uintptr_t stack_top) {
  reclaim_leases(GW_FD_LEASE_UNWIND, NULL, destination, stack_top, 0);
}

void gw_guest_fd_lease_context(uintptr_t destination, uintptr_t low,
                               size_t size) {
  reclaim_leases(GW_FD_LEASE_CONTEXT, NULL, destination, low, size);
}

void gw_guest_fd_lease_end(const void *scope) {
  reclaim_leases(GW_FD_LEASE_SCOPE, scope, 0, 0, 0);
}

void gw_guest_fd_lease_finish(struct gw_signal_target *target) {
  reclaim_leases(GW_FD_LEASE_TARGET, target, 0, 0, 0);
}
