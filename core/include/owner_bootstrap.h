#ifndef GW_OWNER_BOOTSTRAP_H
#define GW_OWNER_BOOTSTRAP_H
#include "borrowed_carrier.h"

struct gw_owner_note {
  char name[4];
  uint32_t type, version;
};

struct gw_owner_proof {
  pid_t tid;
  int image_fd;
};

/* Checked internal launch uses the same process-wide owner as the public
   API. Keep the proof until the owner has consumed the service descriptor. */
#pragma GCC visibility push(hidden)
int gw_owner_start_checked(const struct gw_borrowed_owner_config *,
                           const struct gw_owner_note *, uint64_t *,
                           struct gw_owner_proof *);
void gw_owner_release_proof(struct gw_owner_proof *);
#pragma GCC visibility pop
#endif
