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

const struct native_binding *codec_bindings(enum release_codec, size_t *count);
void *guest_native_enter(JNIEnv *, unsigned slot);
void guest_native_leave(JNIEnv *);
int64_t guest_zstd_call(JNIEnv *, struct zstd_call *);
int owner_zstd_call(struct zstd_call *);
#endif
