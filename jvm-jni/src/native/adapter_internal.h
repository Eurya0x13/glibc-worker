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

/* A pinned owner reference and the original entry for one hook recipe. */
struct gw_jvm_hook {
  jclass owner;
  void *original;
};

/* Published by the Zig lifecycle after every prerequisite has resolved.
 * The VM must quiesce callers around install/restore. */
struct gw_jvm_runtime {
  const struct gw_jvm_shape *shape;
  const struct gw_loader_api_v1 *backend;
  jclass helper;
  /* Field ids on shape->implementation; loaded stays NULL without the flag. */
  jfieldID handle, version, from, loaded;
  /* Static helpers on dev.glibc.worker.JvmAdapter. */
  jmethodID verify, remember, forget, signature;
  jmethodID encode_path, load_error;
  struct gw_jvm_hook hooks[3];
};

struct gw_jvm_image_identity {
  uint64_t device, inode;
};

_Static_assert(sizeof(struct gw_jvm_runtime) == 152 &&
                   offsetof(struct gw_jvm_runtime, hooks) == 104 &&
                   sizeof(struct gw_jvm_hook) == 16,
               "JVM runtime state Zig ABI");

#pragma GCC visibility push(hidden)
extern struct gw_jvm_runtime gw_jvm;
extern const struct gw_jvm_profile_v2 gw_jvm_default_profile;

enum gw_jvm_profile_update_result {
  GW_JVM_PROFILE_STORED,
  GW_JVM_PROFILE_INVALID,
  GW_JVM_PROFILE_INSTALLED,
};
enum gw_jvm_profile_update_result gw_jvm_profile_update(
    const struct gw_jvm_profile_v2 *);

enum gw_jvm_lifecycle_status {
  GW_JVM_LIFECYCLE_READY,
  GW_JVM_LIFECYCLE_NO_TARGET,
  GW_JVM_LIFECYCLE_PATH_LIMIT,
  GW_JVM_LIFECYCLE_BUSY,
  GW_JVM_LIFECYCLE_HELPERS,
  GW_JVM_LIFECYCLE_LIBJAVA_DIGEST,
  GW_JVM_LIFECYCLE_NOT_RESIDENT,
  GW_JVM_LIFECYCLE_WRONG_VM,
  GW_JVM_LIFECYCLE_HOOKS,
  GW_JVM_LIFECYCLE_ROLLED_BACK,
  GW_JVM_LIFECYCLE_RETAINED,
  GW_JVM_LIFECYCLE_NO_ENV,
  GW_JVM_LIFECYCLE_RESTORE_FAILED,
};
enum gw_jvm_lifecycle_status gw_jvm_install(JNIEnv *, const char *,
                                            const char *);
enum gw_jvm_lifecycle_status gw_jvm_restore(JNIEnv *);

void gw_jvm_lock(void);
void gw_jvm_unlock(void);
const struct gw_loader_api_v1 *gw_jvm_query_backend(void);
void *gw_jvm_pin_resident(const char *path);
void gw_jvm_unpin_resident(void *image);
const char *gw_jvm_selected_vm_image(JNIEnv *, void *libjava);
int gw_jvm_identify_image(const char *, struct gw_jvm_image_identity *);
void *gw_jvm_original(void *, const char *,
                      const struct gw_jvm_image_identity *);

jclass gw_jvm_get_class(JNIEnv *, const char *);
jclass gw_jvm_pin_class(JNIEnv *, const char *);
void gw_jvm_drop_local(JNIEnv *, jobject);
void gw_jvm_drop_global_class(JNIEnv *, jclass);
jfieldID gw_jvm_field(JNIEnv *, jclass, const char *, const char *);
jmethodID gw_jvm_method(JNIEnv *, jclass, const char *, const char *, int);
int gw_jvm_check_digest(JNIEnv *, jclass, jmethodID, const char *,
                        const char *);
int gw_jvm_register_hook(JNIEnv *, jclass, const struct gw_jvm_hook_shape *,
                         void *entry);
jthrowable gw_jvm_capture_exception(JNIEnv *);
int gw_jvm_has_exception(JNIEnv *);
void gw_jvm_clear_exception(JNIEnv *);
void gw_jvm_rethrow(JNIEnv *, jthrowable);
jobject gw_jvm_static_object(JNIEnv *, jclass, jmethodID, const jvalue *);
void gw_jvm_static_void(JNIEnv *, jclass, jmethodID, const jvalue *);
jobject gw_jvm_object_field(JNIEnv *, jobject, jfieldID);
jlong gw_jvm_long_field(JNIEnv *, jobject, jfieldID);
void gw_jvm_store_library(JNIEnv *, jobject, jfieldID handle, jfieldID version,
                          jfieldID loaded, jlong, jint);
jbyteArray gw_jvm_new_bytes(JNIEnv *, const char *);
int gw_jvm_read_path(JNIEnv *, jbyteArray, char *, size_t);
const char *gw_jvm_utf_chars(JNIEnv *, jstring);
void gw_jvm_release_utf(JNIEnv *, jstring, const char *);
void gw_jvm_log_load(const char *, uint64_t, jint);
void gw_jvm_log_failed_retirement(uint64_t);
void gw_jvm_log_installed(const struct gw_jvm_profile_v2 *);
void gw_jvm_log_restore(int rollback, int restored);
#pragma GCC visibility pop
#endif
