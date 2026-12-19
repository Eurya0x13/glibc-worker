#define _GNU_SOURCE
#include "signal-user-copy.h"
#include "nonlocal-mask.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>

/* Kernel-mediated copies preserve wait API pointer error behavior.
 * Pre-validating a remainder on success changes nanosleep semantics;
 * a C store on interruption changes EFAULT into SIGSEGV. One preallocated OFD
 * avoids per-signal allocation and does not depend on process_vm_* permissions.
 * https://github.com/torvalds/linux/blob/v6.12/fs/read_write.c
 * https://github.com/torvalds/linux/blob/v6.12/mm/filemap.c
 * See vfs_read(), vfs_write() and filemap_read(). */
static int descriptor = -1;
static struct stat identity;
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "signal-safe scratch lock");
static atomic_bool writer;

static uint64_t lock(int blocked) {
  uint64_t mask = blocked ? 0 : gw_nonlocal_mask_block();
  while (atomic_exchange_explicit(&writer, 1, memory_order_acquire)) {
    while (atomic_load_explicit(&writer, memory_order_relaxed)) {
    }
  }
  return mask;
}

static void unlock(uint64_t mask, int blocked) {
  atomic_store_explicit(&writer, 0, memory_order_release);
  if (!blocked) {
    gw_nonlocal_mask_restore(mask);
  }
}

static int available(void) {
  struct stat observed;
  return descriptor >= 0 && !fstat(descriptor, &observed) &&
         observed.st_dev == identity.st_dev &&
         observed.st_ino == identity.st_ino;
}

int gw_signal_user_copy_prepare(void) {
  if (descriptor >= 0) {
    return 0; /* Serialized bootstrap; the OFD remains process-pinned. */
  }

  int fd = syscall(SYS_memfd_create, "glibc-worker-signal-copy", MFD_CLOEXEC);
  if (fd < 0) {
    return errno;
  }
  unsigned char zero[sizeof(siginfo_t)] = {0};
  int error = 0;
  if (syscall(SYS_pwrite64, fd, zero, sizeof zero, 0) != (long)sizeof zero ||
      fstat(fd, &identity)) {
    error = errno ? errno : EIO;
  }
  if (error) {
    syscall(SYS_close, fd);
    return error;
  }

  descriptor = fd;
  return 0;
}

static int copy(void *destination, const void *source, size_t length, int out,
                int blocked) {
  uintptr_t to = (uintptr_t)destination, from = (uintptr_t)source;
  if (length > UINTPTR_MAX - to || length > UINTPTR_MAX - from) {
    return EFAULT;
  }

  int saved = errno;
  uint64_t mask = lock(blocked);
  int error = available() ? 0 : ENOTSUP;
  for (size_t offset = 0; !error && offset < length;) {
    size_t chunk = length - offset;
    if (chunk > sizeof(siginfo_t)) {
      chunk = sizeof(siginfo_t);
    }
    if (syscall(SYS_pwrite64, descriptor, from + offset, chunk, 0) !=
        (long)chunk) {
      error = out ? EIO : EFAULT;
    } else if (syscall(SYS_pread64, descriptor, to + offset, chunk, 0) !=
               (long)chunk) {
      error = out ? EFAULT : EIO;
    }
    offset += chunk;
  }

  unlock(mask, blocked);
  errno = saved;
  return error;
}

/* A raw read at the end of the scratch file runs the kernel's range/import
 * checks without touching the caller's output bytes or selecting a signal.
 * https://github.com/torvalds/linux/blob/v6.12/fs/read_write.c
 */
static int validate(long number, const void *buffer, size_t count) {
  int saved = errno;
  uint64_t mask = lock(0);
  int error = ENOTSUP;
  if (available()) {
    long result =
        syscall(number, descriptor, buffer, count, sizeof(siginfo_t), 0L);
    error = result < 0 ? errno : result ? EIO : 0;
  }
  unlock(mask, 0);
  errno = saved;
  return error;
}

int gw_signal_user_validate_read(void *buffer, size_t size) {
  return validate(SYS_pread64, buffer, size);
}

int gw_signal_user_validate_readv(const struct iovec *vectors, int count) {
  return validate(SYS_preadv, vectors, (unsigned int)count);
}

int gw_signal_user_copy_in(void *destination, const void *source,
                           size_t length) {
  return copy(destination, source, length, 0, 0);
}

int gw_signal_user_copy_out(void *destination, const void *source,
                            size_t length) {
  return copy(destination, source, length, 1, 0);
}

/* Scatter only revents. Eight entries fit Linux's inline iovec array and
 * bound the time spent with signals blocked, even for large poll sets. */
static int copy_revents(void *destination, const struct pollfd *fds,
                        size_t count, int blocked) {
  uintptr_t base = (uintptr_t)destination;
  if (count > (UINTPTR_MAX - base) / sizeof(*fds)) {
    return EFAULT;
  }
  base += offsetof(struct pollfd, revents);
  if (count == 1) {
    return copy((void *)base, &fds->revents, sizeof(fds->revents), 1, blocked);
  }

  enum { batch = 8 };

  short values[batch];
  struct iovec out[batch];
  _Static_assert(sizeof values <= sizeof(siginfo_t), "scratch capacity");
  int saved = errno, error = 0;
  for (size_t offset = 0; !error && offset < count;) {
    size_t n = count - offset;
    if (n > batch) {
      n = batch;
    }
    for (size_t j = 0; j < n; ++j) {
      values[j] = fds[offset + j].revents;
      out[j].iov_base = (void *)(base + (offset + j) * sizeof(*fds));
      out[j].iov_len = sizeof(short);
    }
    long bytes = (long)(n * sizeof(short));
    uint64_t mask = lock(blocked);
    if (!available()) {
      error = ENOTSUP;
    } else if (syscall(SYS_pwrite64, descriptor, values, bytes, 0L) != bytes) {
      error = EIO;
    } else if (syscall(SYS_preadv, descriptor, out, n, 0L, 0L) != bytes) {
      /* A short transfer already updated the writable prefix. */
      error = EFAULT;
    }
    unlock(mask, blocked);
    offset += n;
  }
  errno = saved;
  return error;
}

int gw_signal_user_copy_revents(void *destination, const struct pollfd *fds,
                                size_t count) {
  return copy_revents(destination, fds, count, 0);
}

int gw_signal_user_copy_in_blocked(void *destination, const void *source,
                                   size_t length) {
  return copy(destination, source, length, 0, 1);
}

int gw_signal_user_copy_out_blocked(void *destination, const void *source,
                                    size_t length) {
  return copy(destination, source, length, 1, 1);
}

int gw_signal_user_copy_revents_blocked(void *destination,
                                        const struct pollfd *fds,
                                        size_t count) {
  return copy_revents(destination, fds, count, 1);
}
