#include <borrowed_carrier.h>
#include <host_bridge.h>
#include <loader_backend.h>
#include <jni_vm_adapter.h>
#include <signal_bootstrap.h>
#include <cerrno>

int main(void) {
  gw_borrowed_owner_config owner = {};
  if (gw_borrowed_owner_start(&owner, nullptr) != EINVAL ||
      gw_host_signal_bootstrap()) {
    return 1;
  }
  const struct gw_loader_api_v1 *api =
      gw_loader_query(GW_LOADER_ABI_V1, sizeof(struct gw_loader_api_v1));
  int rejected = gw_jni_set_carrier_router_v1(NULL, NULL, NULL);
  if (!api || rejected != EINVAL || !gw_jni_get_guest_stubs_v5()) {
    return 1;
  }
  return gw_host_signal_restore();
}
