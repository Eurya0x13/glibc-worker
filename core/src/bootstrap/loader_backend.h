#ifndef GW_BOOTSTRAP_LOADER_BACKEND_H
#define GW_BOOTSTRAP_LOADER_BACKEND_H

#include "loader_image.h"
#include "loader_plan.h"

struct gw_bootstrap_file {
  int fd;
  uint64_t size, device, inode;
  int (*read_at)(int, void *, size_t, uint64_t);
};

struct gw_bootstrap_mapper {
  int (*reserve)(size_t, void **);
  int (*install)(const struct gw_bootstrap_file *, void *,
                 const struct gw_bootstrap_segment *);
  void (*release)(void *, size_t);
};

struct gw_bootstrap_stack_values {
  uintptr_t page_size, uid, euid, gid, egid, hwcap, hwcap2, clock_ticks, vdso;
  unsigned char entropy[16];
};

#pragma GCC visibility push(hidden)
int gw_bootstrap_program(const struct gw_bootstrap_file *);
int gw_bootstrap_note(const struct gw_bootstrap_file *, const char owner[4],
                      Elf64_Word, Elf64_Word);
int gw_bootstrap_map_image(const struct gw_bootstrap_file *, size_t,
                           const struct gw_bootstrap_mapper *,
                           struct gw_bootstrap_image *);
int gw_bootstrap_build_stack(const struct gw_bootstrap_image *, void *, size_t,
                             char **, size_t,
                             int (*)(struct gw_bootstrap_stack_values *),
                             void **);
#pragma GCC visibility pop

#endif
