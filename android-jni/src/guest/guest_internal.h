#ifndef GW_GUEST_INTERNAL_H
#define GW_GUEST_INTERNAL_H
#include <jni.h>
#include "full_bridge.h"
#include "direct_handoff.h"
#include "direct_callout.h"
#pragma GCC visibility push(hidden)

struct gw_guest_env_box {
#ifndef GW_JNI_BORROWED_SERVICE
  JNIEnv env;
#endif
  struct jni_domain_context *dctx;
  const struct gw_host_callout_table *callout;
  uintptr_t owner_tp;
  int depth;
};

static inline uintptr_t gw_guest_tp(void) {
#if defined(__aarch64__)
  return (uintptr_t)__builtin_thread_pointer();
#elif defined(__x86_64__)
  uintptr_t tp;
  __asm__("mov %%fs:0, %0" : "=r"(tp));
  return tp;
#else
  return 0;
#endif
}

/* GNU thread-local state, resolved by the selected GNU TLS provider. */
extern struct full_bridge *G;
extern __thread int gid;
extern __thread uint64_t gmodule;
extern __thread struct gw_guest_env_box fg_env_box;
#ifdef GW_JNI_BORROWED_SERVICE
const void *fg_guest_entries(void);
#else
#define fg_env (fg_env_box.env)
#endif
#define gdepth (fg_env_box.depth)
extern JavaVM fg_vm;
void fg_execute(struct fb_call *);
void fg_execute_direct(struct fb_call *);
#if GW_DIRECT_HANDOFF
const struct gw_host_callout_table *gw_domain_direct_callout(
    struct jni_domain_context **);
#endif
void fg_elf_operation(struct fb_call *);
void gw_guest_elf_operation(struct fb_call *);
JNIEnv *fg_entry_env(void);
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
