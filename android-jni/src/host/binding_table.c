#include <stdlib.h>
#include <string.h>
#include "binding_table.h"
#include "resource_limits.h"

/* C face of the Zig binding registry: the Host supplies the allocator and the
   libffi lifecycle; the registry owns the stable storage, the owned
   descriptors and the (module, code provenance, descriptor) index. Every entry
   point expects bindings_lock (see binding_table.h). */
static struct gw_binding_store *store;

const char *fh_binding_backend(void) {
  return "zig";
}

/* Registry blocks come from the Host heap; NULL fails the lookup or creation.
   Sub-pointer alignments are raised to the minimum posix_memalign accepts. */
static void *allocate(void *context, size_t size, size_t alignment) {
  (void)context;
  void *memory = NULL;
  if (alignment < sizeof(void *)) {
    alignment = sizeof(void *);
  }
  return posix_memalign(&memory, alignment, size) ? NULL : memory;
}

/* Frees only whole allocate results: blocks and the store itself. */
static void deallocate(void *context, void *memory) {
  (void)context;
  free(memory);
}

/* Libffi CIF and closure setup inside a zeroed, still-unpublished object;
   failure lets the registry drop the slot without a visible trace. */
static int prepare(void *context, void *object, uint64_t module,
                   uintptr_t guest, const char *signature) {
  (void)context;
  return fh_binding_prepare(object, module, guest, signature);
}

/* Closure teardown; 0 keeps the entry because a VM thread may still be
   executing its code address. */
static int retire(void *context, void *object) {
  (void)context;
  return fh_binding_retire(object);
}

/* Registry entry point under bindings_lock: create the store lazily on first
   use, then find or prepare the binding; *created and *status drive the
   caller's error mapping and rollback. */
static struct gw_binding_target target_for(
    uintptr_t guest, const struct fb_code_origin *origin) {
  return (struct gw_binding_target){
      .address = guest,
      .serial = origin->serial,
      .provider =
          origin->retention == FB_CODE_INDEPENDENT ? origin->module : 0};
}

struct binding *binding_get(uint64_t module, uintptr_t guest,
                            const struct fb_code_origin *origin,
                            const char *sig, int *created, int *status) {
  if (!store) {
    const struct gw_binding_callbacks callbacks = {
        .object_size = sizeof(struct binding),
        .object_alignment = _Alignof(struct binding),
        .signature_capacity = GW_JNI_DESCRIPTOR_MAX + 1,
        .initial_capacity = GW_BINDING_INITIAL_CAPACITY,
        .allocate = allocate,
        .deallocate = deallocate,
        .prepare = prepare,
        .retire = retire,
    };
    store = gw_binding_store_create(&callbacks);
  }

  if (!store) {
    *created = 0;
    *status = GW_BINDING_MEMORY;
    return NULL;
  }

  void *object = NULL;
  struct gw_binding_target target = target_for(guest, origin);
  *status = gw_binding_store_get(store, module, &target, sig,
                                 strnlen(sig, GW_JNI_DESCRIPTOR_MAX + 1),
                                 &object, created);
  if (*created) {
    ((struct binding *)object)->origin = *origin;
  }
  return object;
}

void binding_discard(struct binding *b) {
  struct gw_binding_target target = target_for(b->guest, &b->origin);
  gw_binding_store_discard(store, b->module, &target, b->sig, strlen(b->sig));
}

int binding_check(uint64_t module, int (*idle)(void *)) {
  return gw_binding_store_check(store, module, idle);
}

int binding_release(uint64_t module) {
  return gw_binding_store_release(store, module);
}

void binding_expose(uint64_t module) {
  gw_binding_store_expose(store, module);
}

int binding_rollback(uint64_t module) {
  return gw_binding_store_rollback(store, module);
}

void binding_finish(void) {
  if (store && gw_binding_store_destroy(store) == GW_BINDING_OK) {
    store = NULL;
  }
}
