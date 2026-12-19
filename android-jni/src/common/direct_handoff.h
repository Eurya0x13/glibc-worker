#ifndef GW_DIRECT_HANDOFF_H
#define GW_DIRECT_HANDOFF_H

#if defined(GW_DOMAIN_JNI) && !defined(GW_DOMAIN_NONLOCAL) && !GW_RPC_PROFILE
#define GW_DIRECT_HANDOFF 1
#else
#define GW_DIRECT_HANDOFF 0
#endif

/* Private SDK frame only. The VM allocates its own carrier storage. */
#define GW_SDK_STATE_BYTES 128

#ifndef __ASSEMBLER__
#include "full_protocol.h"

_Static_assert(sizeof(struct fb_rpc) == 104 && _Alignof(struct fb_rpc) == 8 &&
                   offsetof(struct fb_rpc, module) == 16 &&
                   offsetof(struct fb_rpc, a) == 32 && sizeof(jvalue) == 8,
               "Zig direct handoff ABI");
#pragma GCC visibility push(hidden)
int gw_guest_direct_callback(struct fb_rpc *, uint64_t, int, int,
                             const jvalue *, unsigned, int (*)(struct fb_rpc *),
                             int (*)(void), jvalue *);
void gw_host_direct_callback(struct fb_rpc *, void *, uint64_t *, int *, int *,
                             int *, void (*)(void *, struct fb_rpc *),
                             void (*)(void *));
struct fb_context *gw_domain_direct_context(void);
int gw_domain_direct_yield(struct fb_rpc *);
int gw_domain_direct_resume(void);
#pragma GCC visibility pop
#endif
#endif
