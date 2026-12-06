#ifndef GW_CLOSE_TRANSACTION_H
#define GW_CLOSE_TRANSACTION_H

#include <stdint.h>

enum fh_close_phase {
  FH_CLOSE_COMPLETE,
  FH_CLOSE_PREPARE,
  FH_CLOSE_UNBIND,
  FH_CLOSE_CHECK,
  FH_CLOSE_ELF,
  FH_CLOSE_RELEASE
};

struct fh_close_hook {
  uint64_t *module;
  int *unbind_failed;
  const int *command_error;
};

/* The operations adapt the JNI table, Guest commands, and Host registries.
   The coordinator owns the transaction state and calls finish before
   restoring any exception. */
struct fh_close_ops {
  int (*quarantined)(void);
  int (*step)(void *, uint64_t, enum fh_close_phase);
  void *(*take_exception)(void *);
  void (*discard_exception)(void *, void *);
  void (*restore_exception)(void *, void *);
  int (*finish)(void *, enum fh_close_phase);
};

#pragma GCC visibility push(hidden)
int gw_host_close_transaction(void *, uint64_t, const struct fh_close_hook *,
                              const struct fh_close_ops *);
#pragma GCC visibility pop
#endif
