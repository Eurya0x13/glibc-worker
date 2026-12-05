#ifndef GW_EMBEDDED_RELEASE_CODECS_H
#define GW_EMBEDDED_RELEASE_CODECS_H
#include "session.h"
#include <jni.h>
#include <stddef.h>
#include <stdint.h>

struct native_binding {
  const char *symbol, *signature;
  void *guard;
};

const struct native_binding *lz4_bindings(size_t *count);
void *guest_native_enter(JNIEnv *, unsigned slot);
void guest_native_leave(JNIEnv *);
#endif
