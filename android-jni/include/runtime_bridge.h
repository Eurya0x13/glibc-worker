#ifndef GW_RUNTIME_BRIDGE_H
#define GW_RUNTIME_BRIDGE_H
#include "host_bridge.h"
#include "signal_contract.h"

#define GW_HOST_RUNTIME_CONFIG_V1 1u
#define GW_HOST_RUNTIME_CONFIG_V2 2u
#define GW_HOST_RUNTIME_CONFIG_V3 3u

/* V3, ARM64 Android only. The application owns the process-wide signal
 * registration lifecycle for the duration of the borrowed runtime. */
#define GW_HOST_BORROWED_X18 1u

/* Value 1 belonged to the retired worker backend and is rejected. */
enum gw_execution_backend {
  GW_EXECUTION_SAME_THREAD = 0,
  GW_EXECUTION_BORROWED_CARRIER = 2
};

struct gw_host_runtime_config {
  uint32_t version;
  uint32_t size;
  enum gw_execution_backend backend;

  union {
    uint32_t reserved;           /* V1: required zero. */
    uint32_t guest_notification; /* V2: explicit unused kernel RT number. */
    uint32_t borrowed_options;   /* V3, BORROWED_CARRIER only. */
  };

  const char *loader_path;
  /* GNU loader search path. Include the packaged glibc alias directory. */
  const char *library_path;
  const char *service_path;
  const struct gw_host_bridge_config *bridge;
  const struct gw_signal_contract *signals;
};

#ifdef __cplusplus
extern "C" {
#endif
/* High-level start for one runtime and one selected real VM per process.
 * SAME_THREAD is the zero/default backend. Link the native Host executable
 * with glibc_worker::signal_bootstrap and call gw_host_signal_bootstrap before
 * loading the VM. Use gw_host_signal_contract_init after reserving any
 * optional signal channels. The launcher selects and starts its own JVM.
 * Paths must refer to the matching packaged loader, GNU service and libc.
 * Returns zero or an errno value. Validation failures that leave the bridge
 * NEW admit a corrected retry without creating helpers. Once the bridge
 * claims initialization, failure is terminal: retain mappings and dispose of
 * the process, never retry start. An existing relay is borrowed; otherwise
 * startup creates and owns it before admitting GNU code.
 * The selected VM is obtained from env by the bridge, not created here.
 * Use a dedicated bootstrap/lifecycle thread. Its context zero is the GNU
 * supervisor's control channel; application JNI calls use other VM threads.
 * Overlapping lifecycle calls return EBUSY before accessing that channel.
 *
 * BORROWED_CARRIER uses the paired carrier-compatible GNU package after ART
 * startup. Supply its installed image catalog, zero guest_notification and
 * NULL signals. Deploy modules reviewed for the borrowed-carrier ABI. On
 * ARM64, GW_HOST_BORROWED_X18 allows GNU code to use x18. Start after ART and
 * the selected VM have installed their final kernel actions. Keep those
 * actions and their images live until runtime shutdown. */
int gw_host_runtime_start(JNIEnv *env, const struct gw_host_runtime_config *);

/* Release an idle calling thread's Guest JNI context before detaching from the
 * selected VM. Calling on the lifecycle thread leaves its control lane live. */
int gw_host_runtime_release_thread(void);

/* Optional VM callback before detaching a native pthread. Pass its current
 * JNIEnv while JNI is still valid. No context, the owner and Guest-origin
 * attachments require no action. On failure keep the thread attached.
 * EBUSY permits a retry after the active call or lifecycle operation. */
int gw_host_runtime_detach_v1(JNIEnv *env);

/* Signal-handler diagnostic on an active ARM64 borrowed carrier. After
 * interrupting Guest execution, returns the suspended Host register selected
 * for entry into its native action. Async-signal-safe and does not set errno.
 * ENOENT means the calling thread has no active borrowed continuation. */
int gw_host_runtime_borrowed_signal_x18(uintptr_t *saved);

/* Call on the startup thread after quiescing calls and closing modules.
 * Success does not unload the runtime, destroy the VM or reclaim idle domain
 * continuations. The bridge and signal router stay mapped until process exit.
 * EBUSY permits retry after producers quiesce and Guest descriptors close.
 * Once shutdown commits, a failed owner acknowledgement or dispatcher join
 * returns terminal EIO. A completed shutdown returns EALREADY on repetition. */
int gw_host_runtime_shutdown(void);
#ifdef __cplusplus
}
#endif
#endif
