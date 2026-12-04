#ifndef GW_EMBEDDED_OWNER_RECOVERY_H
#define GW_EMBEDDED_OWNER_RECOVERY_H
#include "context-events.h"

struct recovery_endpoint;

int embedded_recovery_prepare(struct recovery_endpoint *, const char *,
                              gw_libc_context_hook, int (*)(void));
int embedded_recovery_finish(struct recovery_endpoint *);

#endif
