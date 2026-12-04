#ifndef GW_EMBEDDED_HOST_WORKER_H
#define GW_EMBEDDED_HOST_WORKER_H
#include "../snappy-art/session.h"
#include <jni.h>
#include <stddef.h>

int worker_lifecycle(JavaVM *vm, uint64_t id, struct worker_sample *sample,
                     int pinned, char *out, size_t capacity, int *closer_tid);
#endif
