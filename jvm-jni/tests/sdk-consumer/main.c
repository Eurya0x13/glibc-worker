#include <borrowed_carrier.h>
#include <host_bridge.h>
#include <loader_backend.h>
#include <jni_vm_adapter.h>
#include <dlopen_backend.h>
#include <signal_bootstrap.h>
#include <errno.h>

int main(void) {
  if (gw_borrowed_owner_start(NULL, NULL) != EINVAL ||
      gw_borrowed_carrier_retire(NULL) != EINVAL ||
      gw_host_signal_bootstrap() || full_host_state() != GW_HOST_NEW) {
    return 1;
  }

  const struct gw_loader_api_v1 *api =
      gw_loader_query(GW_LOADER_ABI_V1, sizeof(struct gw_loader_api_v1));
  int rejected = gw_jni_set_carrier_router_v1(NULL, NULL, NULL);
  if (gw_dlopen_scope_enter(0) || gw_dlopen_scope_leave(0)) {
    return 1;
  }

  struct gw_signal_contract signals;
  if (!api || rejected != EINVAL || !gw_jni_get_guest_stubs_v5() ||
      gw_host_signal_contract_init(&signals)) {
    return 1;
  }
  return gw_host_signal_restore();
}
