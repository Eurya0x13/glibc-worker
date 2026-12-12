#pragma once
#include <jni.h>
#include <string.h>
#include "host_bridge.h"
#ifdef __ANDROID__
#include <dlfcn.h>
#endif

struct fh_array_policy {
  int cache, small_bytes;
};

static inline struct fh_array_policy fh_array_copy_policy(JNIEnv *env,
                                                          uint32_t flags) {
  if (flags & GW_HOST_DISABLE_ARRAY_COPY_CACHE) {
    return (struct fh_array_policy){0, 0};
  }
#ifdef __ANDROID__
  /* Inspect the selected VM's table. ART and HotSpot can share a process.
     Only opt known HotSpot copies into the small byte buffer pool. */
  Dl_info info;
  if (dladdr((const void *)(*env)->GetByteArrayElements, &info) &&
      info.dli_fname) {
    const char *slash = strrchr(info.dli_fname, '/');
    const char *name = slash ? slash + 1 : info.dli_fname;
    if (!strcmp(name, "libjvm.so")) {
      return (struct fh_array_policy){1, 1};
    }
    if (!strcmp(name, "libart.so") || !strcmp(name, "libartd.so")) {
      return (struct fh_array_policy){!!(flags & GW_HOST_ARRAY_COPY_CACHE), 0};
    }
  }
#else
  (void)env;
#endif
  return (struct fh_array_policy){1, 0};
}
