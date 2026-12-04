#ifndef GW_EMBEDDED_MANAGED_RECOVERY_H
#define GW_EMBEDDED_MANAGED_RECOVERY_H
#include "../../snappy-art/session.h"
#include <jni.h>

int managed_recovery_run(JNIEnv *, struct session *);

#endif
