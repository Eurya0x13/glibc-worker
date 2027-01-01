#ifndef GW_TEST_SNAPPY_SIGNAL_H
#define GW_TEST_SNAPPY_SIGNAL_H

#include <jni.h>
#include <stdbool.h>

int snappy_signal_prepare(void);
int snappy_signal_sdk(bool active);
jint JNICALL snappy_signal(JNIEnv *, jclass, jboolean);
jboolean JNICALL snappy_matches(JNIEnv *, jclass, jobject, jobject, jint);

#endif
