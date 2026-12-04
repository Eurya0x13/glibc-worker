#ifndef GW_ARM64_DISPOSITIONS_H
#define GW_ARM64_DISPOSITIONS_H
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Read-only ARM64 rt_sigaction snapshot. The last argument is the kernel
 * sigset size; the Android libc and GNU user-space layouts need not agree. */
struct action_snapshot {
  unsigned long words[65][4];
};

static inline int snapshot(struct action_snapshot *out) {
  memset(out, 0, sizeof *out);
  for (int i = 1; i <= 64; i++) {
    if (syscall(SYS_rt_sigaction, i, NULL, out->words[i], sizeof(uint64_t))) {
      return -1;
    }
  }
  return 0;
}

static inline uint64_t difference(const struct action_snapshot *a,
                                  const struct action_snapshot *b) {
  uint64_t bits = 0;
  for (int i = 1; i <= 64; i++) {
    if (memcmp(a->words[i], b->words[i], sizeof a->words[i])) {
      bits |= UINT64_C(1) << (i - 1);
    }
  }
  return bits;
}
#endif
