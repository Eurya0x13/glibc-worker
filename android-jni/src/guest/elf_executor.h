#ifndef GW_ELF_EXECUTOR_H
#define GW_ELF_EXECUTOR_H
#include <stdatomic.h>
#include <stdint.h>

struct fb_call;

enum gw_elf_origin { GW_ELF_GUEST_PTHREAD, GW_ELF_OWNER, GW_ELF_CARRIER };

struct gw_elf_mailbox {
  _Atomic uintptr_t request;
  _Atomic int done;
};

struct gw_elf_executor_ops {
  void (*lock)(void);
  void (*unlock)(void);
  void (*notify_owner)(void);
  void (*park)(_Atomic int *, int);
  void (*wake)(_Atomic int *);
  void (*execute)(struct fb_call *);
};

#pragma GCC visibility push(hidden)
void gw_elf_submit(struct gw_elf_mailbox *, int, struct fb_call *,
                   const struct gw_elf_executor_ops *);
void gw_elf_poll(struct gw_elf_mailbox *, const struct gw_elf_executor_ops *);
#pragma GCC visibility pop
#endif
