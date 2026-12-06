#ifndef GW_ENTRY_REFERENCES_H
#define GW_ENTRY_REFERENCES_H

#include <stdint.h>
#include "full_protocol.h"

/* Caller-owned stack storage. Only the current Host carrier may use the
   frame or its overflow. Zig owns the contents. */
struct entry_local_frame {
  _Alignas(8) unsigned char storage[392];
};

_Static_assert(sizeof(jvalue) == 8 && _Alignof(jvalue) == 8,
               "Zig JNI value layout");
_Static_assert(FB_ARGS + 1 <= 4096, "A single lease covers native arguments");
_Static_assert(sizeof(struct entry_local_frame) == 392 &&
                   _Alignof(struct entry_local_frame) == 8,
               "Zig entry-local reference frame layout");

static inline int gw_entry_ref_tagged(jobject token) {
  return (uint32_t)(uintptr_t)token >= UINT32_C(0xffffffe0);
}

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
