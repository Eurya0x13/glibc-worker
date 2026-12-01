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
                                      const char *signature) {
  char types[FB_ARGS], result;
  int count;
  if (!sig_types(signature, types, &count, &result)) {
    return 4;
  }

  plan->types[0] = plan->types[1] = &ffi_type_pointer;
  for (int i = 0; i < count; i++) {
    plan->types[i + 2] = jni_ffi_type(types[i]);
  }

  return ffi_prep_cif(&plan->cif, FFI_DEFAULT_ABI, count + 2,
                      jni_ffi_type(result), plan->types) == FFI_OK
             ? 0
             : 5;
}

enum plan_state { PLAN_EMPTY, PLAN_BUILDING, PLAN_READY };

struct native_plan_entry {
  _Atomic int state;
  char signature[FB_SIG];
  struct native_plan plan;
};

#define FG_PLAN_BUCKETS 32
#define FG_PLAN_WAYS 2

struct native_plan_cache {
  struct native_plan_entry entries[FG_PLAN_BUCKETS][FG_PLAN_WAYS];
};

/* Entries carry only the ABI and Guest libffi primitive types. No module,
   function address or JNI reference survives unload here. A full bucket or
   concurrent writer uses the caller's private plan without waiting. Published
   entries stay immutable across nested calls, nonlocal jumps and unload. */
static inline int lookup_native_plan(struct native_plan_cache *cache,
                                     const char *signature,
                                     struct native_plan *scratch,
                                     struct native_plan **result) {
  size_t length = strnlen(signature, FB_SIG);
  if (length < 3 || length == FB_SIG) {
    return 4;
  }

  /* Only a bucket hint. An exact comparison below distinguishes descriptors
     with the same shape without hashing a long class name byte by byte. */
  unsigned hash = (unsigned)length * 31 + (unsigned char)signature[1];
  hash = hash * 31 + (unsigned char)signature[length / 2];
  hash = hash * 31 + (unsigned char)signature[length - 2];
  hash = hash * 31 + (unsigned char)signature[length - 1];
  struct native_plan_entry *bucket = cache->entries[hash % FG_PLAN_BUCKETS];
  for (unsigned i = 0; i < FG_PLAN_WAYS; i++) {
    struct native_plan_entry *entry = &bucket[i];
    int state = atomic_load_explicit(&entry->state, memory_order_acquire);
    if (state == PLAN_READY) {
      if (!strcmp(entry->signature, signature)) {
        *result = &entry->plan;
        return 0;
      }
      continue;
    }

    /* A concurrent builder may be preparing the same signature. Leave the
       other way available and use a private plan for this call. */
    if (state != PLAN_EMPTY ||
        !atomic_compare_exchange_strong(&entry->state, &state, PLAN_BUILDING)) {
      break;
    }

    int error = prepare_native_plan(&entry->plan, signature);
    if (error) {
      atomic_store(&entry->state, PLAN_EMPTY);
      return error;
    }
    memcpy(entry->signature, signature, length + 1);
    atomic_store_explicit(&entry->state, PLAN_READY, memory_order_release);
    *result = &entry->plan;
    return 0;
  }

  *result = scratch;
  return prepare_native_plan(scratch, signature);
}
#endif
