#define _GNU_SOURCE
#include "borrowed-signal-frame.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int gw_signal_stack_allocate(struct gw_signal_stack_storage *storage) {
  long page = sysconf(_SC_PAGESIZE);
  if (page <= 0) {
    return EINVAL;
  }

  size_t usable = 4 * (size_t)page + 64 * 1024;
  size_t size = usable + 2 * (size_t)page;
  void *mapping =
      mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    return errno;
  }
  void *base = (char *)mapping + page;
  if (mprotect(base, usable, PROT_READ | PROT_WRITE)) {
    int error = errno;
    munmap(mapping, size);
    return error;
  }

  storage->mapping = mapping;
  storage->size = size;
  storage->stack = (stack_t){.ss_sp = base, .ss_size = usable};
  return 0;
}

int gw_signal_stack_release(struct gw_signal_stack_storage *storage) {
  if (!storage->mapping) {
    return 0;
  }
  if (munmap(storage->mapping, storage->size)) {
    return errno;
  }
  *storage = (struct gw_signal_stack_storage){0};
  return 0;
}

#if defined(__aarch64__)
void gw_borrowed_signal_snapshot(ucontext_t *copy, const ucontext_t *source) {
  *copy = *source;
  copy->uc_link = NULL;
  unsigned char *records = copy->uc_mcontext.__reserved;
  size_t size = sizeof copy->uc_mcontext.__reserved;

  /* The AArch64 EXTRA record contains a pointer into the original signal
   * frame. Regular inline records remain available in the Guest copy.
   * https://github.com/torvalds/linux/blob/v6.12/arch/arm64/include/uapi/asm/sigcontext.h
   */
  for (size_t offset = 0; offset + 8 <= size;) {
    uint32_t header[2];
    memcpy(header, records + offset, sizeof header);
    if (!header[0]) {
      break;
    }
    if (header[0] == UINT32_C(0x45585401) || header[1] < 16 || header[1] % 16 ||
        header[1] > size - offset) {
      memset(records + offset, 0, size - offset);
      break;
    }
    offset += header[1];
  }
}
#elif defined(__x86_64__)
void gw_borrowed_signal_snapshot(ucontext_t *copy, const ucontext_t *source) {
  /* Linux points fpregs into a separate kernel-owned frame. Preserve the
   * legacy FXSAVE prefix and clear the advertised extension in both headers.
   * https://github.com/torvalds/linux/blob/v6.12/arch/x86/include/uapi/asm/sigcontext.h
   * https://github.com/torvalds/linux/blob/v6.12/arch/x86/include/uapi/asm/ucontext.h
   */
  enum { UC_FP_XSTATE = 1, FXSAVE_EXTENDED_HEADER = 464 };

  *copy = (ucontext_t){.uc_flags = source->uc_flags & ~UC_FP_XSTATE,
                       .uc_stack = source->uc_stack,
                       .uc_mcontext = source->uc_mcontext};
  memcpy(&copy->uc_sigmask, &source->uc_sigmask, sizeof(uint64_t));
  if (source->uc_mcontext.fpregs) {
    copy->__fpregs_mem = *source->uc_mcontext.fpregs;
    unsigned char *state = (unsigned char *)&copy->__fpregs_mem;
    memset(state + FXSAVE_EXTENDED_HEADER, 0,
           sizeof copy->__fpregs_mem - FXSAVE_EXTENDED_HEADER);
    copy->uc_mcontext.fpregs = &copy->__fpregs_mem;
  }
}
#endif
