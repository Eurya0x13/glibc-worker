#pragma once
#include <jni.h>
#include <string.h>
#include "host_bridge.h"
#ifdef __ANDROID__
#include <dlfcn.h>
#endif

static inline int fh_array_copy_enabled(JNIEnv *env, uint32_t flags) {
  if (flags & GW_HOST_DISABLE_ARRAY_COPY_CACHE) {
    return 0;
  }
  if (flags & GW_HOST_ARRAY_COPY_CACHE) {
    return 1;
  }
#ifdef __ANDROID__
  /* ART may return a direct pointer for large arrays. Inspect the selected
     VM's table once: ART and an embedded HotSpot can share this process. */
  Dl_info info;
  if (dladdr((const void *)(*env)->GetByteArrayElements, &info) &&
      info.dli_fname) {
    const char *slash = strrchr(info.dli_fname, '/');
    const char *name = slash ? slash + 1 : info.dli_fname;
    if (!strcmp(name, "libart.so") || !strcmp(name, "libartd.so")) {
      return 0;
    }
  }
#else
  (void)env;
#endif
  return 1;
}
