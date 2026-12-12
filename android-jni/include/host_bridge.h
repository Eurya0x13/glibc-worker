#ifndef GW_HOST_BRIDGE_H
#define GW_HOST_BRIDGE_H
#include "loader_backend.h"
#define GW_HOST_BRIDGE_CONFIG_V1 1u
#define GW_HOST_BRIDGE_CONFIG_V2 2u

enum gw_host_bridge_flags {
  GW_HOST_VM_ADAPTER = 1,
  GW_HOST_DIRECT_IMAGES = 2,
  /* Force size-based caching even when the selected JNI table is ART's. */
  GW_HOST_ARRAY_COPY_CACHE = 4,
  /* Force VM Elements for all sizes. Takes precedence over the enable bit. */
  GW_HOST_DISABLE_ARRAY_COPY_CACHE = 8,
  /* Require a VM-provided, stack-aware JNIEnv router on borrowed ARM64. */
  GW_HOST_VM_ENV = 16,
  /* Direct VM jobject and ID values for the entire runtime. Requires VM_ENV. */
  GW_HOST_VM_HANDLES = 32
};

struct gw_host_bridge_config {
  uint32_t abi_version;
  uint32_t struct_size;
  uint32_t flags;
  const char *native_directory;
  const char *image_catalog;
  /* V2: actual libjava of the already running HotSpot. V1 uses
   * native_directory. */
  const char *jre_library_path;
};

#define GW_HOST_BRIDGE_CONFIG_V1_SIZE \
  offsetof(struct gw_host_bridge_config, jre_library_path)

/* Lifecycle of the single bridge bound to one selected target VM. ART and an
   embedded JRE are distinct VMs; only the selected VM's JNIEnv may enter here.
   STOPPED and QUARANTINED are terminal for this process. */
enum gw_host_state {
  GW_HOST_NEW,
  GW_HOST_STARTING,
  GW_HOST_STARTED, /* Host initialized; Guest handshake still required. */
  GW_HOST_READY,
  GW_HOST_STOPPING,
  GW_HOST_STOPPED,
  GW_HOST_QUARANTINED
};

#ifdef __cplusplus
extern "C" {
#endif
/* Any-thread atomic diagnostic snapshot; does not pin resources or prove that
   shutdown/cancellation is safe. No API here kills the process. */
enum gw_host_state full_host_state(void);
#ifdef __cplusplus
}
#endif
#endif
