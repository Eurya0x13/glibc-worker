#ifndef GW_JVM_ADAPTER_INTERNAL_H
#define GW_JVM_ADAPTER_INTERNAL_H
#include "jvm_adapter.h"
#include <pthread.h>
#include <stddef.h>

/* Static recipe for one hooked native: the declaring class, the name and
 * descriptor RegisterNatives must match, the libjava export holding the
 * original implementation, and the replacement proxy. */
struct gw_jvm_hook_shape {
  const char *owner, *name, *descriptor, *symbol;
  int is_static;
  void *proxy;
};

/* One loader family: the class whose fields the proxies publish into,
 * whether it has the JDK 8-9 `loaded` flag, and the hook slots in the fixed
 * order load, unload, find. */
struct gw_jvm_shape {
  const char *implementation;
  int has_loaded_field;
  struct gw_jvm_hook_shape hooks[3];
};

_Static_assert(sizeof(struct gw_jvm_hook_shape) == 48 &&
                   sizeof(struct gw_jvm_shape) == 160 &&
                   offsetof(struct gw_jvm_shape, hooks) == 16,
               "JVM hook recipe Zig ABI");
_Static_assert(GW_JVM_CLASSLOADER_8 == 1 && GW_JVM_CLASSLOADER_10 == 2 &&
                   GW_JVM_CLASSLOADER_10_THROW == 3 &&
                   GW_JVM_NATIVE_LIBRARIES_15 == 4 &&
                   GW_JVM_NATIVE_LIBRARIES_18 == 5 &&
                   GW_JVM_NATIVE_LIBRARIES_19 == 6,
               "JVM loader family Zig ABI");

/* Resolved state for one slot: the pinned owner class, the replacement
 * entry used for registration and the original entry used for rollback. */
struct gw_jvm_hook {
  jclass owner;
  JNINativeMethod replacement, original;
};

/* Process-wide singleton. `lock` serializes profile updates against
 * install/restore; it cannot pause other VM threads. `installed` doubles as
 * the failed-rollback latch: it stays set so state the live proxies use is
 * never released. */
struct gw_jvm_adapter {
  pthread_mutex_t lock;
  int installed;
  const struct gw_jvm_shape *shape;
  const struct gw_loader_api_v1 *backend;
  void *libjava;
  jclass helper;
  /* Field ids on shape->implementation; loaded stays NULL without the flag. */
  jfieldID handle, version, from, loaded;
  /* Static helpers on dev.glibc.worker.JvmAdapter. */
  jmethodID verify, remember, forget, signature;
  jmethodID encode_path, load_error;
  struct gw_jvm_hook hooks[3];
};
extern struct gw_jvm_adapter gw_jvm;

#pragma GCC visibility push(hidden)
/* NULL for an unknown family. */
const struct gw_jvm_shape *gw_jvm_shape(uint32_t family);
/* Read under the adapter lock. Zig copies a reviewed replacement and owns
 * its storage. The configured default comes from the build profile header. */
extern const struct gw_jvm_profile_v2 gw_jvm_default_profile;
const struct gw_jvm_profile_v2 *gw_jvm_profile_current(void);

enum gw_jvm_profile_update_result {
  GW_JVM_PROFILE_STORED,
  GW_JVM_PROFILE_INVALID,
  GW_JVM_PROFILE_INSTALLED,
};
enum gw_jvm_profile_update_result gw_jvm_profile_update(
    const struct gw_jvm_profile_v2 *);
/* Locks the adapter and reports whether it is installed. */
int gw_jvm_profile_lock(void);
void gw_jvm_profile_unlock(void);
#pragma GCC visibility pop

/* Raises UnsatisfiedLinkError unless an exception is already pending. */
void gw_jvm_throw(JNIEnv *, const struct gw_loader_error *);
/* GW_OK: published into the impl object. GW_PASS: not a Guest image, caller
 * uses the original path. GW_ERROR: failed; throw_if_fail only decides the
 * loader-not-found policy. */
int gw_jvm_open(JNIEnv *, jobject, jstring, int throw_if_fail);
/* GW_PASS when the handle is not backend-owned; errors throw. */
int gw_jvm_close(JNIEnv *, uint64_t);
/* Host trampoline address for a JNI export, or 0 when the lookup failed;
 * requires a live Guest handle. */
jlong gw_jvm_find(JNIEnv *, uint64_t, jstring);
#endif
