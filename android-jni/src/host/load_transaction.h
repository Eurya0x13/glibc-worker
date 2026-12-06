#ifndef GW_LOAD_TRANSACTION_H
#define GW_LOAD_TRANSACTION_H

#include <jni.h>
#include <stdint.h>

struct load_frame {
  uint64_t module;
  int local_depth;
};

/* Private callbacks for the load coordinator. Only a completed step returns
   nonzero. The original failure and rollback failure have separate
   diagnostics until the transaction decides which to report. */
enum fh_load_step {
  FH_LOAD_COMMIT,
  FH_LOAD_STOP_ADMISSION,
  FH_LOAD_UNBIND,
  FH_LOAD_RETIRE_BINDINGS,
  FH_LOAD_ABORT,
  FH_LOAD_SWEEP,
  FH_LOAD_COPY_ROLLBACK_ERROR,
};

struct fh_load_operations {
  int (*enter)(void *, struct load_frame *);
  void (*leave)(void *, const struct load_frame *);
  jint (*open)(void *);
  int (*step)(void *, enum fh_load_step);
  int (*is_quarantined)(void);
  void (*reject)(void *);
  void (*quarantine)(void *, const char *, int rollback);
  jthrowable (*take_exception)(void *);
  void (*discard_exception)(void *, jthrowable);
  void (*restore_exception)(void *, jthrowable);
};

_Static_assert(JNI_ERR == -1, "Zig load coordinator JNI status ABI");

#pragma GCC visibility push(hidden)
jint gw_host_load_transaction(void *, const struct fh_load_operations *);
#pragma GCC visibility pop

#endif
