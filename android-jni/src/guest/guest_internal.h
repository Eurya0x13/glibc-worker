#ifndef GW_GUEST_INTERNAL_H
#define GW_GUEST_INTERNAL_H
#include <jni.h>
#include "full_bridge.h"
#include "direct_handoff.h"
#include "direct_callout.h"
#pragma GCC visibility push(hidden)
/* GNU thread-local state, resolved by the selected GNU TLS provider. */
extern struct full_bridge *G;
extern __thread int gid, gdepth;
extern __thread uint64_t gmodule;
extern __thread JNIEnv fg_env;
extern JavaVM fg_vm;
void fg_execute(struct fb_call *);
void fg_execute_direct(struct fb_call *);
#if GW_DIRECT_HANDOFF
const struct gw_host_callout_table *gw_domain_direct_callout(
    struct jni_domain_context **);
#endif
void fg_elf_operation(struct fb_call *);
void gw_guest_elf_operation(struct fb_call *);
int fg_valid(JNIEnv *);
jvalue fg_rpc(JNIEnv *, int, const jvalue *, unsigned count);
void fg_pump(void);
#if GW_RPC_PROFILE
int fg_profile_prepare(struct fb_context *);
int fg_profile_enter(struct fb_context *);
void fg_profile_leave(void);
#endif
#pragma GCC visibility pop
#endif
