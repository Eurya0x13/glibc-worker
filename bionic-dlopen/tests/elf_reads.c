#include "elf_route.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

enum fault { NONE, INTERRUPT, SHORT, END, IO_ERROR };
static enum fault fault;
static unsigned calls;

ssize_t __real_pread(int, void *, size_t, off_t);

ssize_t __wrap_pread(int fd, void *buffer, size_t length, off_t offset) {
  ++calls;
  if (fault == INTERRUPT && calls == 2) {
    errno = EINTR;
    return -1;
  }
  if (fault == END && calls == 2) {
    return 0;
  }
  if (fault == IO_ERROR && calls == 2) {
    errno = EIO;
    return -1;
  }
  if (fault == SHORT && length > 7) {
    length = 7;
  }
  return __real_pread(fd, buffer, length, offset);
}

int main(int argc, char **argv) {
  assert(argc == 2);
  for (fault = NONE; fault <= IO_ERROR; ++fault) {
    struct gw_loader_error status;
    calls = 0;
    int kind = gw_elf_classify(argv[1], &status);
    printf("fault=%d kind=%d calls=%u code=%d\n", fault, kind, calls,
           status.code);
    /* Header, program headers, dynamic table, names and version records. */
    if (fault == NONE) {
      assert(calls <= 5);
    }
    assert(calls >= 2);
    if (fault == END || fault == IO_ERROR) {
      assert(kind == GW_ELF_ERROR && status.code == GW_E_IMAGE);
    } else {
      assert(kind == GW_ELF_GLIBC && !status.code);
    }
  }
}
