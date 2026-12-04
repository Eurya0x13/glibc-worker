#ifndef GW_EMBEDDED_HOST_CARRIER_FAULT_H
#define GW_EMBEDDED_HOST_CARRIER_FAULT_H
#include "../../snappy-art/session.h"
#include <jni.h>

int host_carrier_fault(struct session *, JNIEnv *, int, int (*)(enum request));
int host_carrier_fault_install(int);
int host_carrier_fault_release(int);

#endif
