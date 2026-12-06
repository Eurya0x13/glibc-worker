#ifndef GW_GUEST_IMAGE_REGISTRY_H
#define GW_GUEST_IMAGE_REGISTRY_H

#include <jni.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include "module_id.h"

struct link_map;

typedef jint (*gw_guest_onload)(JavaVM *, void *);
typedef void (*gw_guest_onunload)(JavaVM *, void *);

struct gw_guest_image_mapping {
  void *handle;
  struct link_map *map;
  uint64_t serial;
};

struct gw_guest_image_hooks {
  gw_guest_onload load;
  gw_guest_onunload unload;
};

enum gw_guest_image_presence {
  GW_GUEST_IMAGE_STALE,
  GW_GUEST_IMAGE_RESERVED,
  GW_GUEST_IMAGE_CALLABLE,
};

enum gw_guest_image_unload {
  GW_GUEST_UNLOAD_INVALID,
  GW_GUEST_UNLOAD_SKIP,
  GW_GUEST_UNLOAD_INVOKE,
};

/* The registry publishes the exact id and a mapping bit in an unused id bit.
 * This snapshot gives no ownership. The Host's execution scope pins the
 * image until the call returns. */
#define GW_GUEST_IMAGE_MAPPED (UINT64_C(1) << 40)
#pragma GCC visibility push(hidden)
extern const _Atomic uint64_t gw_guest_image_views[FB_MODULES];
#pragma GCC visibility pop

/* The caller validates the index using fb_module_index(). */
static inline enum gw_guest_image_presence gw_guest_image_probe(int slot,
                                                                uint64_t id) {
  uint64_t word =
      atomic_load_explicit(&gw_guest_image_views[slot], memory_order_acquire);
  if ((word & ~GW_GUEST_IMAGE_MAPPED) != id) {
    return GW_GUEST_IMAGE_STALE;
  }
  return word & GW_GUEST_IMAGE_MAPPED ? GW_GUEST_IMAGE_CALLABLE
                                      : GW_GUEST_IMAGE_RESERVED;
}

/* All state operations below require the Guest registry mutex. Release it
 * before passing any copied handle or callback to GNU libc or JNI. The caller
 * continues to own the underlying image through its Host transaction. */
#pragma GCC visibility push(hidden)
int gw_guest_image_reserve(uint64_t);
void gw_guest_image_record_mapping(uint64_t,
                                   const struct gw_guest_image_mapping *);
int gw_guest_image_record_hooks(uint64_t, const struct gw_guest_image_hooks *);
int gw_guest_image_handle(uint64_t, void **);
int gw_guest_image_load_hook(uint64_t, gw_guest_onload *);
int gw_guest_image_commit(uint64_t);
enum gw_guest_image_unload gw_guest_image_prepare_unload(uint64_t, int legacy,
                                                         gw_guest_onunload *);
int gw_guest_image_begin_close(uint64_t, void **);
void gw_guest_image_finish_close(uint64_t, int closed);
uint64_t gw_guest_image_provider(const struct link_map *, uint64_t serial);
#pragma GCC visibility pop

_Static_assert(FB_MODULES == 64 && !(FB_MODULE_MASK & GW_GUEST_IMAGE_MAPPED) &&
                   sizeof(_Atomic uint64_t) == sizeof(uint64_t) &&
                   _Alignof(_Atomic uint64_t) == _Alignof(uint64_t),
               "Zig Guest image admission ABI");
_Static_assert(sizeof(struct gw_guest_image_mapping) == 24 &&
                   offsetof(struct gw_guest_image_mapping, serial) == 16 &&
                   sizeof(struct gw_guest_image_hooks) == 16,
               "Zig Guest image snapshot ABI");

#endif
