#ifndef GW_GUEST_SIGNAL_IO_H
#define GW_GUEST_SIGNAL_IO_H

struct gw_signal_target;

/* Install GNU libc's consuming and descriptor callbacks after the logical
 * registry and kernel syscall entry have been initialized. */
int gw_guest_signal_io_install(struct gw_signal_target *(*)(void));
#endif
