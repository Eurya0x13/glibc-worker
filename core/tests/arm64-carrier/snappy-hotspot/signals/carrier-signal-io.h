#ifndef GW_CARRIER_SIGNAL_IO_H
#define GW_CARRIER_SIGNAL_IO_H
#include "../../snappy-art/session.h"

/* The Host sender records the kernel wait before asking the owner to send. */
enum carrier_io_case {
  CARRIER_IO_QUEUE,
  CARRIER_IO_TIMED_WAIT,
  CARRIER_IO_SUSPEND,
  CARRIER_IO_READ_INTERRUPT,
  CARRIER_IO_READ_RESTART,
  CARRIER_IO_POLL_INTERRUPT,
};

struct carrier_io_case_state {
  enum carrier_io_case test;
  _Atomic int handler, returned;
  uint64_t previous;
  int detail, mask_saved, saved_errno;
};

int guest_carrier_io(struct carrier_io_case_state *);
int guest_carrier_io_finish(struct carrier_io_case_state *);
int guest_carrier_io_send(struct session *, int release);
int host_carrier_io(struct carrier_signal_sample *, int (*)(enum request));
#endif
