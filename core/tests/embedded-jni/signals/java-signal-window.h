#ifndef GW_EMBEDDED_JAVA_SIGNAL_WINDOW_H
#define GW_EMBEDDED_JAVA_SIGNAL_WINDOW_H
#include <jni.h>
#include <jvmti.h>
#include <stdatomic.h>
#include <stdint.h>

struct java_signal_window {
  JNIEnv *env;
  jvmtiEnv *ti;
  jclass type;
  jmethodID method;
  jobject control;
};

struct java_signal_evidence {
  uintptr_t begin, end;
  uint64_t checksum;
  int interpreted;
};

int java_signal_prepare(struct java_signal_window *, JNIEnv *, _Atomic int *,
                        int interpreted);
int java_signal_execute(const struct java_signal_window *, uint64_t *);
int java_signal_finish(struct java_signal_window *, uintptr_t,
                       struct java_signal_evidence *);

#endif
