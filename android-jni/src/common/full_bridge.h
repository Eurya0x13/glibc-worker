#ifndef FULL_BRIDGE_H
#define FULL_BRIDGE_H
#include "full_protocol.h"
#include "host_bridge.h"
struct shared;
void full_host_poll(void);
int full_guest_start(struct shared *, int);
void full_guest_poll(void);
#endif
