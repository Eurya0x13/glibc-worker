#include "borrowed_carrier.h"
#include <errno.h>

int gw_borrowed_carrier_retire(const struct gw_borrowed_carrier *carrier) {
  if (!carrier || !carrier->token || !carrier->ticket || !carrier->finish) {
    return EINVAL;
  }
  if (!carrier->detach) {
    return ENOTSUP;
  }

  void *token = carrier->token;
  uint64_t ticket = carrier->ticket;
  int (*detach)(void *, uint64_t) = carrier->detach;
  int error = carrier->finish(token, ticket);
  if (error) {
    return error == EBUSY || error == ESRCH ? error : EOWNERDEAD;
  }
  return detach(token, ticket) ? EOWNERDEAD : 0;
}
