#ifndef GW_SNAPPY_HOST_TRANSFER_H
#define GW_SNAPPY_HOST_TRANSFER_H
#include "../snappy-art/session.h"
#include <jni.h>

jint host_transfer(JNIEnv *env, jobject codec, jobject source, jint offset,
                   jint length, jobject destination, jint position, int array,
                   int compress, void *entry,
                   int (*submit)(struct snappy_transfer *));
#endif
