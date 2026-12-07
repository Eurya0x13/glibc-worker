#ifndef GW_COMMAND_FRAME_H
#define GW_COMMAND_FRAME_H

#include "full_protocol.h"

struct gw_command_input {
  const struct gw_jni_plan *plan;
  const char *symbol;
  const jvalue *arguments;
  size_t argument_count, symbol_length;
  uint64_t module;
  uintptr_t function;
  uint32_t shape;
  int operation;
};

struct gw_command_reply {
  jvalue value;
  int error;
};

/* This layout is shared with Zig; no change to the Guest mailbox ABI. */
_Static_assert(sizeof(jvalue) == 8 && _Alignof(jvalue) == 8,
               "JNI command values must occupy an aligned 64-bit slot");
_Static_assert(sizeof(struct fb_call) == 2880 &&
                   offsetof(struct fb_call, request) == 0 &&
                   offsetof(struct fb_call, module) == 8 &&
                   offsetof(struct fb_call, native_plan) == 32 &&
                   offsetof(struct fb_call, diagnostic) == 296 &&
                   offsetof(struct fb_call, args) == 808 &&
                   offsetof(struct fb_call, result) == 2864 &&
                   offsetof(struct fb_call, op) == 2872,
               "Zig command frame must match the shared mailbox");
_Static_assert(FB_NATIVE_TYPED == 9, "Zig command discriminator must match C");

#pragma GCC visibility push(hidden)
/* Called after admission and before the request's release publication. */
int gw_host_command_push(struct fb_call *, int *depth,
                         const struct gw_command_input *);
void gw_host_command_push_direct(struct fb_call *, int *depth,
                                 const struct gw_command_input *);
/* Copy the reply while the slot still belongs to this call. */
struct gw_command_reply gw_host_command_pop(const struct fb_call *, int *depth,
                                            int index, char *diagnostic);
#pragma GCC visibility pop

#endif
