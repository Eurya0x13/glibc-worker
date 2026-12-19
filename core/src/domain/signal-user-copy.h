#ifndef GW_SIGNAL_USER_COPY_H
#define GW_SIGNAL_USER_COPY_H
#include <poll.h>
#include <stddef.h>
#include <sys/uio.h>

/* Bootstrap prepares one process-owned, preallocated scratch OFD. Every copy
 * physically blocks catchable signals and holds its short writer. Raw kernel
 * I/O preserves EFAULT/partial-copy behavior without touching caller memory in
 * C. The application must not close or replace this runtime-owned descriptor.
 * An absent/different descriptor in a private FD table fails with ENOTSUP. */
int gw_signal_user_copy_prepare(void);
int gw_signal_user_copy_in(void *, const void *, size_t);
int gw_signal_user_copy_out(void *, const void *, size_t);
int gw_signal_user_copy_revents(void *, const struct pollfd *, size_t);
/* Only inside a gw_nonlocal_mask_block() region. The writer, OFD check,
 * kernel-mediated copy and errno handling are unchanged. */
int gw_signal_user_copy_in_blocked(void *, const void *, size_t);
int gw_signal_user_copy_out_blocked(void *, const void *, size_t);
int gw_signal_user_copy_revents_blocked(void *, const struct pollfd *, size_t);
int gw_signal_user_validate_read(void *, size_t);
int gw_signal_user_validate_readv(const struct iovec *, int);
#endif
