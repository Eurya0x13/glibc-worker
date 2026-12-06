#ifndef GW_GUEST_JUMP_RECORDS_H
#define GW_GUEST_JUMP_RECORDS_H
#include <stddef.h>
#include <stdint.h>

struct gw_domain_native_checkpoint;
struct jni_domain_signal;

struct native_stack {
  uintptr_t low;
  size_t size;
};

enum jump_record_kind { GW_JUMP_BUFFER, GW_JUMP_CAPTURED, GW_JUMP_PREPARED };

/* C supplies native observations. The Guest ledger owns the stored copy. */
struct jump_record {
  const void *buffer;
  const void *link;
  struct gw_domain_native_checkpoint *owner;
  struct jni_domain_signal *signal;
  const void *host_guard;
  uint64_t generation, module;
  uintptr_t sp, pc;
  struct native_stack stack;
  enum jump_record_kind kind;
  int depth, rpc_top;
};

struct jump_position {
  uintptr_t sp, pc;
};

/* Reserve zero-initialized storage only in the optional native-unwind service.
   Zig owns this state and its mmap pages. */
struct jump_ledger {
  _Alignas(uintptr_t) unsigned char opaque[16];
};

_Static_assert(sizeof(struct jump_record) == 104 &&
                   offsetof(struct jump_record, stack) == 72 &&
                   offsetof(struct jump_record, kind) == 88 &&
                   offsetof(struct jump_record, rpc_top) == 96 &&
                   sizeof(struct native_stack) == 16 &&
                   sizeof(struct jump_position) == 16 &&
                   sizeof(struct jump_ledger) == 16 &&
                   _Alignof(struct jump_ledger) == 8,
               "Guest jump records Zig ABI");

#pragma GCC visibility push(hidden)
uint64_t gw_guest_jump_generation(struct jump_ledger *);
struct jump_record *gw_guest_jump_find(struct jump_ledger *, const void *);
struct jump_record *gw_guest_jump_find_context(
    struct jump_ledger *, const void *,
    void (*position)(const void *, struct jump_position *));
void gw_guest_jump_publish(struct jump_ledger *, const struct jump_record *);
void gw_guest_jump_forget_frame(struct jump_ledger *,
                                struct gw_domain_native_checkpoint *);
void gw_guest_jump_forget_signal(struct jump_ledger *,
                                 struct jni_domain_signal *,
                                 const void *active);
struct native_stack gw_guest_jump_find_stack(struct jump_ledger *, uintptr_t,
                                             const void *replacing);
void gw_guest_jump_release(struct jump_ledger *);
#pragma GCC visibility pop
#endif
