#ifndef GW_ENTRY_REFERENCES_H
#define GW_ENTRY_REFERENCES_H

#include <stdint.h>
#include "full_protocol.h"

/* Caller-owned stack storage. Only the current Host carrier may use the
   frame or its overflow. Layout matches Frame in entry_references.zig. */
struct entry_local_frame {
  struct entry_local_frame *previous;
  uint64_t first_epoch;
  unsigned argc;
  unsigned live;
  int level;
  int has_table_refs;
  unsigned callback_live;
  /* Keep the receiver and the overflow check next to the frame header.
     Callback metadata is only accessed after creating additional locals. */
  void *overflow;
  jobject references[37];
  uint64_t callback_epochs[4];
  int callback_levels[4];
};

_Static_assert(sizeof(jvalue) == 8 && _Alignof(jvalue) == 8,
               "Zig JNI value layout");
_Static_assert(FB_ARGS + 1 <= 4096, "A single lease covers native arguments");
_Static_assert(sizeof(struct entry_local_frame) == 392 &&
                   _Alignof(struct entry_local_frame) == 8 &&
                   offsetof(struct entry_local_frame, first_epoch) == 8 &&
                   offsetof(struct entry_local_frame, argc) == 16 &&
                   offsetof(struct entry_local_frame, has_table_refs) == 28 &&
                   offsetof(struct entry_local_frame, callback_live) == 32 &&
                   offsetof(struct entry_local_frame, overflow) == 40 &&
                   offsetof(struct entry_local_frame, references) == 48 &&
                   offsetof(struct entry_local_frame, callback_epochs) == 344 &&
                   offsetof(struct entry_local_frame, callback_levels) == 376,
               "Zig entry-local reference frame layout");

static inline int gw_entry_ref_tagged(jobject token) {
  return (uint32_t)(uintptr_t)token >= UINT32_C(0xffffffe0);
}

static inline jobject gw_entry_ref_encode(uint64_t epoch) {
  return (jobject)(uintptr_t)(((epoch >> 5) << 32) | UINT64_C(0xffffffe0) |
                              (epoch & 31U));
}

static inline jobject gw_entry_ref_fast_resolve(
    const struct entry_local_frame *top, jobject token) {
  if (__builtin_expect(top != NULL, 1)) {
    uint64_t raw = (uint64_t)(uintptr_t)token;
    uint64_t epoch = ((raw >> 32) << 5) | (raw & 31U);
    uint64_t offset = epoch - top->first_epoch;
    if (__builtin_expect(offset < top->argc, 1)) {
      return top->references[offset];
    }
  }
  return NULL;
}

int gw_entry_refs_lease(uint64_t *out_start, uint64_t *out_end);
int gw_entry_refs_begin(struct entry_local_frame **, struct entry_local_frame *,
                        int level, jvalue *, const int *slots, int count);
jobject gw_entry_refs_add(struct entry_local_frame *, int level, jobject);
void gw_entry_refs_mark_shared(struct entry_local_frame *);
jobject gw_entry_refs_get(struct entry_local_frame *, jobject);
int gw_entry_refs_remove(struct entry_local_frame *, jobject);
int gw_entry_refs_retire(struct entry_local_frame **, int level,
                         unsigned *retired);
int gw_entry_refs_resolve_args(struct entry_local_frame *, jvalue *,
                               const char *types, int count, int *shared,
                               int *invalid);

#endif
