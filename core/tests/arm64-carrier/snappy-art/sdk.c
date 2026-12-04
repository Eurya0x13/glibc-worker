#include "sdk.h"
#include "dlopen_backend.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static struct session *probe;
static const struct gw_dlopen_api_v1 *api;
static uint64_t handle;
static int resolved, opened, found, closed;

int snappy_await(_Atomic int *field) {
  for (int i = 0; i < 8000; i++) {
    int value = atomic_load(field);
    if (value) {
      return value == 1 ? 0 : -value;
    }
    usleep(1000);
  }
  return ETIMEDOUT;
}

int snappy_quarantine(int rc) {
  gw_dlopen_quarantine();
  return rc;
}

/* The single Java carrier sends OPEN/FIND. Java join, UnregisterNatives and
 * releasing the scope precede the coordinator's CLOSE. Data lives in the
 * process-wide fixture even when an owner response times out. */
static int request(enum request op, struct gw_loader_error *error) {
  atomic_store(&probe->complete, 0);
  atomic_store(&probe->request, op);
  int rc = snappy_await(&probe->complete);
  if (rc) {
    char message[80];
    snprintf(message, sizeof message, "Snappy owner operation %d failed (%d)",
             op, rc);
    gw_dlopen_quarantine();
    return gw_dlopen_fail(error, GW_E_QUARANTINED, message);
  }
  return GW_OK;
}

static int resolve(void *context, const char *path, char image[GW_LOADER_PATH],
                   struct gw_loader_error *error, void *unused) {
  (void)context;
  (void)unused;
  if (strcmp(path, probe->module) ||
      snprintf(image, GW_LOADER_PATH, "%s", path) >= GW_LOADER_PATH) {
    return gw_dlopen_fail(error, GW_E_IMAGE, "Unexpected Snappy image");
  }
  resolved++;
  return GW_OK;
}

static int load(void *context, uint64_t id, const char *image,
                int32_t *metadata, struct gw_loader_error *error) {
  (void)context;
  if (handle || snprintf(probe->module, sizeof probe->module, "%s", image) >=
                    (int)sizeof probe->module) {
    return gw_dlopen_fail(error, GW_E_IMAGE, "Invalid Snappy load");
  }
  if (request(OPEN, error) != GW_OK) {
    return GW_ERROR;
  }
  handle = id;
  *metadata = 0;
  opened++;
  return GW_OK;
}

static int find(void *context, uint64_t id, const char *symbol,
                const char *binding, void **entry,
                struct gw_loader_error *error) {
  (void)context;
  (void)binding;
  if (id != handle || snprintf(probe->symbol, sizeof probe->symbol, "%s",
                               symbol) >= (int)sizeof probe->symbol) {
    return gw_dlopen_fail(error, GW_E_ARGUMENT, "Invalid Snappy lookup");
  }
  if (request(FIND, error) != GW_OK) {
    return GW_ERROR;
  }
  *entry = probe->entry;
  if (!*entry) {
    return GW_NOT_FOUND;
  }
  found++;
  return GW_OK;
}

static int close_module(void *context, uint64_t id,
                        struct gw_loader_error *error) {
  (void)context;
  if (id != handle) {
    return gw_dlopen_fail(error, GW_E_HANDLE, "Unexpected Snappy handle");
  }
  if (request(CLOSE, error) != GW_OK) {
    return GW_ERROR;
  }
  closed++;
  return GW_OK;
}

static uint64_t current_module(void *context) {
  (void)context;
  return 0;
}

int snappy_open(struct session *p, struct snappy_exports *exports) {
  const struct gw_dlopen_config config = {
      .transport = {load, close_module, find, current_module},
      .resolve_image = resolve};
  struct gw_dlopen_library library;
  struct gw_loader_error error;
  api = gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api);
  probe = p;
  if (!api || gw_dlopen_configure(&config, &error) != GW_OK ||
      gw_dlopen_activate(&error) != GW_OK ||
      api->open(NULL, p->module, GW_OPEN_AUTO, &library, &error) != GW_OK ||
      !handle || library.handle != handle || !api->owns_handle(handle) ||
      resolved != 1 || opened != 1) {
    return EPROTO;
  }

  struct {
    const char *symbol, *signature;
    void **entry;
  } methods[] = {
      {"Java_org_xerial_snappy_SnappyNative_rawUncompress__JJJ", "(JJJ)J",
       &exports->decode},
      {"Java_org_xerial_snappy_SnappyNative_uncompressedLength__JJ", "(JJ)J",
       &exports->size},
      {"Java_org_xerial_snappy_SnappyNative_isValidCompressedBuffer__JJJ",
       "(JJJ)Z", &exports->valid}};

  for (size_t i = 0; i < sizeof methods / sizeof methods[0]; i++) {
    if (api->find(NULL, handle, methods[i].symbol, methods[i].signature,
                  methods[i].entry, &error) != GW_OK ||
        !*methods[i].entry) {
      return snappy_quarantine(EPROTO);
    }
  }
  void *missing = NULL;
  if (api->find(NULL, handle, "gw_absent_snappy_export", NULL, &missing,
                &error) != GW_NOT_FOUND ||
      missing || found != 3 || !gw_dlopen_scope_enter(handle)) {
    return snappy_quarantine(EPROTO);
  }
  return 0;
}

int snappy_leave_scope(void) {
  return gw_dlopen_scope_leave(handle) ? 0 : snappy_quarantine(EPROTO);
}

int snappy_close(void) {
  struct gw_loader_error error;
  void *entry = NULL;
  if (api->close(NULL, handle, &error) != GW_OK || closed != 1 ||
      api->module_state(handle) != GW_MODULE_STALE ||
      api->find(NULL, handle, "retired", NULL, &entry, &error) != GW_ERROR ||
      error.code != GW_E_HANDLE || gw_dlopen_stop(&error) != GW_OK) {
    return snappy_quarantine(EPROTO);
  }
  return 0;
}
