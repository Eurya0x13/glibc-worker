#include "elf_route.h"
#include <sys/stat.h>

_Static_assert(GW_ELF_ERROR == -1 && GW_ELF_UNMARKED == 0 && GW_ELF_GLIBC == 1,
               "classifier result ABI");
_Static_assert(GW_E_ARGUMENT == 1 && GW_E_IMAGE == 3 && GW_E_CAPACITY == 5,
               "classifier error ABI");
_Static_assert(GW_LOADER_DIAGNOSTIC == 512, "classifier diagnostic ABI");

/* Zig 0.16 leaves Linux libc stat layouts to the embedding toolchain. */
__attribute__((visibility("hidden"))) int gw_elf_regular_size(int fd,
                                                              uint64_t *size) {
  struct stat status;
  if (fstat(fd, &status) || status.st_size < 0 || !S_ISREG(status.st_mode)) {
    return 0;
  }
  *size = (uint64_t)status.st_size;
  return 1;
}
