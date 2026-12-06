#ifndef GW_GUEST_NATIVE_PLAN_H
#define GW_GUEST_NATIVE_PLAN_H
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include "jni_signature.h"

/* The CIF retains the argument type array. Keep both in the Guest for the
   whole ffi_call, including while Java reenters or suspends this frame. */
struct native_plan {
  ffi_cif cif;
  ffi_type *types[FB_ARGS + 2];
};

static inline int prepare_native_plan(struct native_plan *plan,
                                      const struct gw_jni_plan *layout) {
  plan->types[0] = plan->types[1] = &ffi_type_pointer;
  for (unsigned i = 0; i < layout->count; i++) {
    plan->types[i + 2] = jni_ffi_type(layout->types[i]);
  }

  return ffi_prep_cif(&plan->cif, FFI_DEFAULT_ABI, layout->count + 2,
                      jni_ffi_type(layout->result), plan->types) == FFI_OK
             ? 0
             : 5;
}

enum plan_state { PLAN_EMPTY, PLAN_BUILDING, PLAN_READY };

struct native_plan_entry {
  _Atomic int state;
  struct gw_jni_plan layout;
  struct native_plan plan;
};

#define FG_PLAN_BUCKETS 32
#define FG_PLAN_WAYS 2
#define FG_PLAN_PROBES 4

_Static_assert((FG_PLAN_BUCKETS & (FG_PLAN_BUCKETS - 1)) == 0,
               "odd probe strides require a power-of-two bucket count");

struct native_plan_cache {
  struct native_plan_entry entries[FG_PLAN_BUCKETS][FG_PLAN_WAYS];
};

/* Try a single bucket. Published CIFs never move, even across recursive
   calls and module unload. A concurrent builder uses the caller's private
   plan so signal reentry cannot wait on an interrupted writer. */
static inline int lookup_plan_bucket(struct native_plan_entry *bucket,
                                     const struct gw_jni_plan *layout,
                                     struct native_plan *scratch,
                                     struct native_plan **result) {
  for (unsigned i = 0; i < FG_PLAN_WAYS; i++) {
    struct native_plan_entry *entry = &bucket[i];
    int state = atomic_load_explicit(&entry->state, memory_order_acquire);
    if (state == PLAN_READY) {
      if (entry->layout.count == layout->count &&
          entry->layout.result == layout->result &&
          !memcmp(entry->layout.types, layout->types, layout->count)) {
        *result = &entry->plan;
        return 0;
      }
      continue;
    }

    if (state != PLAN_EMPTY ||
        !atomic_compare_exchange_strong(&entry->state, &state, PLAN_BUILDING)) {
      *result = scratch;
      return prepare_native_plan(scratch, layout);
    }

    int error = prepare_native_plan(&entry->plan, layout);
    if (error) {
      atomic_store(&entry->state, PLAN_EMPTY);
      return error;
    }
    memcpy(&entry->layout, layout,
           offsetof(struct gw_jni_plan, types) + layout->count);
    atomic_store_explicit(&entry->state, PLAN_READY, memory_order_release);
    *result = &entry->plan;
    return 0;
  }
  return -1;
}

static inline int lookup_native_layout(struct native_plan_cache *cache,
                                       const struct gw_jni_plan *layout,
                                       struct native_plan *scratch,
                                       struct native_plan **result) {
  if (layout->count > FB_ARGS) {
    return 4;
  }

  unsigned hash = layout->hash;
  unsigned bucket = hash % FG_PLAN_BUCKETS;

  /* The low bits selected the home bucket. Reuse the upper bits for an odd
     stride without rehashing long descriptors after a collision. */
  unsigned stride = (hash / FG_PLAN_BUCKETS) | 1u;
  for (unsigned probe = 0; probe < FG_PLAN_PROBES; probe++) {
    int error =
        lookup_plan_bucket(cache->entries[bucket], layout, scratch, result);
    if (error >= 0) {
      return error;
    }
    bucket = (bucket + stride) % FG_PLAN_BUCKETS;
  }

  *result = scratch;
  return prepare_native_plan(scratch, layout);
}

/* Used by the native plan fixtures. Production passes the bound plan. */
static inline int lookup_native_plan(struct native_plan_cache *cache,
                                     const char *signature,
                                     struct native_plan *scratch,
                                     struct native_plan **result) {
  struct gw_jni_plan layout;
  if (gw_jni_parse(signature, &layout) != GW_JNI_VALID) {
    return 4;
  }
  return lookup_native_layout(cache, &layout, scratch, result);
}
#endif
