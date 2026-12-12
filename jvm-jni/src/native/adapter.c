#define _GNU_SOURCE
#include "adapter_internal.h"
#include "jni_vm_adapter.h"
#include "dlopen_backend.h"
#include "jre-adapter-profile.h"
#include <stdio.h>

#if !defined(GW_JVM_PROFILE_NAME) || !defined(GW_JVM_LIBJAVA_SHA256) || \
    !defined(GW_JVM_LIBJVM_SHA256) || !defined(GW_JVM_PROFILE_FAMILY)
#error \
    "Define GW_JVM_PROFILE_NAME, GW_JVM_LIBJAVA_SHA256, GW_JVM_LIBJVM_SHA256 " \
    "and GW_JVM_PROFILE_FAMILY"
#endif

_Static_assert(sizeof(struct gw_jvm_profile_v2) == 272 &&
                   offsetof(struct gw_jvm_profile_v2, family) == 8 &&
                   offsetof(struct gw_jvm_profile_v2, libjvm_sha256) == 205,
               "JVM profile Zig ABI");
_Static_assert(GW_LOADER_PATH == 4096, "JVM path limit Zig ABI");

const struct gw_jvm_profile_v2 gw_jvm_default_profile = {
    .abi_version = GW_JVM_PROFILE_ABI_V2,
    .struct_size = sizeof(struct gw_jvm_profile_v2),
    .family = GW_JVM_PROFILE_FAMILY,
    .name = GW_JVM_PROFILE_NAME,
    .libjava_sha256 = GW_JVM_LIBJAVA_SHA256,
    .libjvm_sha256 = GW_JVM_LIBJVM_SHA256};

static pthread_mutex_t adapter_lock = PTHREAD_MUTEX_INITIALIZER;

void gw_jvm_lock(void) {
  pthread_mutex_lock(&adapter_lock);
}

void gw_jvm_unlock(void) {
  pthread_mutex_unlock(&adapter_lock);
}

int gw_jvm_jni_set_profile(const struct gw_jvm_profile_v2 *profile,
                           struct gw_loader_error *error) {
  switch (gw_jvm_profile_update(profile)) {
    case GW_JVM_PROFILE_STORED:
      return GW_OK;
    case GW_JVM_PROFILE_INSTALLED:
      return gw_dlopen_fail(error, GW_E_BUSY, "JVM adapter is installed");
    case GW_JVM_PROFILE_INVALID:
      return gw_dlopen_fail(error, GW_E_ARGUMENT,
                            "Invalid JVM family, profile ABI or SHA256");
  }
  __builtin_unreachable();
}

static int report(enum gw_jvm_lifecycle_status result,
                  struct gw_loader_error *error) {
  if (result == GW_JVM_LIFECYCLE_READY) {
    return GW_OK;
  }

  static const struct {
    enum gw_loader_code code;
    const char *message;
  } diagnostics[] = {
      [GW_JVM_LIFECYCLE_NO_TARGET] = {GW_E_ARGUMENT,
                                      "JVM environment and path required"},
      [GW_JVM_LIFECYCLE_PATH_LIMIT] = {GW_E_ARGUMENT, "libjava path too long"},
      [GW_JVM_LIFECYCLE_BUSY] = {GW_E_BUSY, "JVM adapter is installed"},
      [GW_JVM_LIFECYCLE_HELPERS] = {GW_E_BRIDGE,
                                    "Cannot resolve JVM adapter helper"},
      [GW_JVM_LIFECYCLE_LIBJAVA_DIGEST] =
          {GW_E_IMAGE, "JVM adapter profile does not match libjava SHA256"},
      [GW_JVM_LIFECYCLE_NOT_RESIDENT] =
          {GW_E_IMAGE,
           "Reviewed libjava path is not resident in target process"},
      [GW_JVM_LIFECYCLE_WRONG_VM] =
          {GW_E_IMAGE, "Target VM identity or actual libjvm SHA256 mismatch"},
      [GW_JVM_LIFECYCLE_HOOKS] =
          {GW_E_BRIDGE,
           "JVM classes, fields or native methods differ from profile"},
      [GW_JVM_LIFECYCLE_ROLLED_BACK] =
          {GW_E_BRIDGE,
           "JVM adapter registration failed and originals restored"},
      [GW_JVM_LIFECYCLE_RETAINED] =
          {GW_E_BRIDGE,
           "JVM adapter rollback failed; process disposal required"},
      [GW_JVM_LIFECYCLE_NO_ENV] = {GW_E_ARGUMENT, "JVM environment required"},
      [GW_JVM_LIFECYCLE_RESTORE_FAILED] = {GW_E_BRIDGE,
                                           "Cannot restore JVM native methods"},
  };

  return gw_dlopen_fail(error, diagnostics[result].code,
                        diagnostics[result].message);
}

int gw_jvm_adapter_install(JNIEnv *env, const char *directory,
                           const char *library, struct gw_loader_error *error) {
  return report(gw_jvm_install(env, directory, library), error);
}

int gw_jvm_adapter_restore(JNIEnv *env, struct gw_loader_error *error) {
  return report(gw_jvm_restore(env), error);
}

void gw_jvm_log_installed(const struct gw_jvm_profile_v2 *profile) {
  if (gw_jvm.signature == NULL) {
    printf("BAMBOO_GUEST_LOADER abi=1 descriptor=hotspot\n");
  }
  printf(
      "JVM_ARTIFACT {\"family\":%u,\"libjava_sha256\":\"%s\","
      "\"libjvm_sha256\":\"%s\",\"resident\":true,\"vm_bound\":true}\n",
      profile->family, profile->libjava_sha256, profile->libjvm_sha256);
  printf("LOAD_PROXY installed=1 family=%u profile=%s libjava_sha256=%s\n",
         profile->family, profile->name, profile->libjava_sha256);
}

void gw_jvm_log_restore(int rollback, int restored) {
  printf("LOAD_PROXY %s=%d\n", rollback ? "install_rollback" : "restored",
         restored);
}

/* v1 VM-adapter table; registration keeps this pointer until process exit,
 * so it must have static storage. */
static const struct gw_jni_vm_adapter_v1 adapter = {
    GW_JNI_VM_ADAPTER_V1, sizeof adapter, gw_jvm_adapter_install,
    gw_jvm_adapter_restore};

/* Must run before the public bridge starts: afterwards the adapter set is
 * frozen. Until then, re-registering the same table stays GW_OK. */
int gw_jvm_jni_register(void) {
  return gw_jni_register_vm_adapter(&adapter);
}

/* Auto-register at DSO load; hosts that never call gw_jvm_jni_register get
 * the same table. */
__attribute__((constructor)) static void register_adapter(void) {
  if (gw_jvm_jni_register() != GW_OK) {
    fprintf(stderr, "JVM_JNI adapter_registration_failed=1\n");
  }
}
