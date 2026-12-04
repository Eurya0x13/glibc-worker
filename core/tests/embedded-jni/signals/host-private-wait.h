#ifndef GW_HOST_PRIVATE_WAIT_H
#define GW_HOST_PRIVATE_WAIT_H
#include "host-carrier-signal.h"

int host_private_wait_run(struct carrier_signal_sample *, int (*)(enum request),
                          JNIEnv *);
#endif
