#ifndef GW_HOST_WAIT_H
#define GW_HOST_WAIT_H
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Explicit Host wait entrypoints for a launcher that already started a VM.
 * Link glibc_worker::signal_interpose. Keep its libc aliases local when
 * embedding the archive in a shared library. No global router is started.
 * Prepare once at serialized startup before calling the explicit sleeps. */
int gw_host_wait_prepare(void);
int gw_host_poll(struct pollfd *, nfds_t, int timeout);
int gw_host_ppoll(struct pollfd *, nfds_t, const struct timespec *,
                  const sigset_t *);
int gw_host_epoll_wait(int, struct epoll_event *, int count, int timeout);
/* Absolute CLOCK_MONOTONIC deadline, or NULL. Returns the native futex
 * result, including EAGAIN if a producer changed the word while retrying. */
int gw_host_wait_futex(void *word, uint32_t expected,
                       const struct timespec *deadline);
int gw_host_clock_nanosleep(clockid_t, int flags, const struct timespec *,
                            struct timespec *);
int gw_host_nanosleep(const struct timespec *, struct timespec *);

/* Call on Host TLS with a verified private Guest transport signal frame,
 * before entering Guest. True means the frame belongs to an adapted wait.
 * Ordinary Host signals must use the visible delivery entry/return pair
 * when registered on a carrier that supports overlapping Guest delivery. */
int gw_host_wait_guest_signal(void *context);
void gw_host_wait_host_signal_enter(void *context);
void gw_host_wait_host_signal_return(void);

#ifdef __cplusplus
}
#endif
#endif
