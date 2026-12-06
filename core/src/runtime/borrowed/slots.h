#ifndef GW_CARRIER_SLOTS_H
#define GW_CARRIER_SLOTS_H

#define GW_TRIAL_BLOCK_SLOTS 16
#define GW_TRIAL_SLOT_BYTES 16
#define GW_TRIAL_BLOCK_NEXT (GW_TRIAL_BLOCK_SLOTS * GW_TRIAL_SLOT_BYTES)

#ifndef __ASSEMBLER__
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct gw_trial_slot {
  uintptr_t physical;
  uintptr_t logical;
};

struct trial_lifetime {
  struct pthread *pd;
  struct dtor_list *dtors;
  struct gw_trial_slot *mapping;
  uint64_t ticket;
  unsigned int users;
  bool bad_dtor;
};

struct gw_trial_block {
  struct gw_trial_slot slots[GW_TRIAL_BLOCK_SLOTS];
  struct gw_trial_block *next;
  struct trial_lifetime life[GW_TRIAL_BLOCK_SLOTS];
};

_Static_assert(sizeof(struct gw_trial_slot) == GW_TRIAL_SLOT_BYTES,
               "carrier slot assembly layout");
_Static_assert(offsetof(struct gw_trial_block, next) == GW_TRIAL_BLOCK_NEXT,
               "carrier block assembly layout");

extern struct gw_trial_block *__gw_trial_blocks;

static inline struct pthread *gw_trial_pthread_from_tp(void *tp) {
#if TLS_DTV_AT_TP
  return (struct pthread *)tp - 1;
#else
  return tp;
#endif
}

static inline struct trial_lifetime *gw_trial_find(struct gw_trial_block *block,
                                                   uintptr_t physical) {
  if (!physical) {
    return NULL;
  }
  for (; block; block = __atomic_load_n(&block->next, __ATOMIC_ACQUIRE)) {
    for (size_t i = 0; i < GW_TRIAL_BLOCK_SLOTS; i++) {
      if (__atomic_load_n(&block->slots[i].physical, __ATOMIC_ACQUIRE) ==
          physical) {
        return &block->life[i];
      }
    }
  }
  return NULL;
}
#elif defined(__aarch64__)

.macro GW_TRIAL_FIND tp, cursor, scratch, found, missing
	adrp	\cursor, __gw_trial_local_blocks
	add	\cursor, \cursor, :lo12:__gw_trial_local_blocks
	ldar	\cursor, [\cursor]
.Lgw_block_\@:
	cbz	\cursor, \missing
.rept GW_TRIAL_BLOCK_SLOTS
	ldar	\scratch, [\cursor]
	cmp	\scratch, \tp
	b.eq	\found
	add	\cursor, \cursor, #GW_TRIAL_SLOT_BYTES
.endr
	ldar	\cursor, [\cursor]
	b	.Lgw_block_\@
.endm

#elif defined(__x86_64__)

.macro GW_TRIAL_FIND tp, cursor, found, missing
	movq	__gw_trial_local_blocks(%rip), \cursor
.Lgw_block_\@:
	testq	\cursor, \cursor
	jz	\missing
.rept GW_TRIAL_BLOCK_SLOTS
	cmpq	(\cursor), \tp
	je	\found
	addq	$GW_TRIAL_SLOT_BYTES, \cursor
.endr
	movq	(\cursor), \cursor
	jmp	.Lgw_block_\@
.endm

#endif

#endif
