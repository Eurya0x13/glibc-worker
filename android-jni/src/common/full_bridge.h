#ifndef FULL_BRIDGE_H
#define FULL_BRIDGE_H
#include "full_protocol.h"
#include "host_bridge.h"
struct shared;
void full_host_poll(void);
void full_guest_start(struct shared *);
void full_guest_poll(void);
#endif
