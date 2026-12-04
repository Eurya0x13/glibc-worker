#ifndef GW_EMBEDDED_OWNER_WORKER_H
#define GW_EMBEDDED_OWNER_WORKER_H
#include "../snappy-art/session.h"

int owner_worker_hooks(struct session *p);
void owner_worker_scope(uint64_t module);
#endif
