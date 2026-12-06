#ifndef GW_BOOTSTRAP_LOADER_PLAN_H
#define GW_BOOTSTRAP_LOADER_PLAN_H

#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#define GW_BOOTSTRAP_PHDR_CAPACITY 64

struct gw_bootstrap_segment {
  size_t page_offset, page_size;
  size_t image_offset, file_size;
  uint64_t file_offset;
  int protection;
};

struct gw_bootstrap_plan {
  size_t mapped_size, count;
  struct gw_bootstrap_segment segments[GW_BOOTSTRAP_PHDR_CAPACITY];
};

/* Takes the bounded PHDR array from the file reader. The planner does not
 * map or read any files, and leaves the plan untouched on error. */
__attribute__((visibility("hidden"))) int gw_bootstrap_plan(
    const Elf64_Ehdr *, const Elf64_Phdr *, uint64_t file_size,
    size_t page_size, struct gw_bootstrap_plan *);

#endif
