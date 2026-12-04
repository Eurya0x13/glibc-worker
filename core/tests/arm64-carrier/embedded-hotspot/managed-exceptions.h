#ifndef GW_DUAL_VM_MANAGED_EXCEPTIONS_H
#define GW_DUAL_VM_MANAGED_EXCEPTIONS_H
#include <jni.h>

enum managed_stage {
  ART_BEFORE = 1,
  HOTSPOT_FIRST,
  ART_LIVE,
  HOTSPOT_REATTACHED,
  ART_FINAL
};

int managed_exceptions(JNIEnv *, JavaVM *, enum managed_stage);
int managed_mapped_file(JNIEnv *, JavaVM *, int);
#endif
