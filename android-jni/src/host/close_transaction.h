#ifndef GW_CLOSE_TRANSACTION_H
#define GW_CLOSE_TRANSACTION_H

/* Private C ABI for the Zig close coordinator. A step returns nonzero
   only when its resources are known safe for the next step. */
enum fh_close_phase {
  FH_CLOSE_COMPLETE,
  FH_CLOSE_PREPARE,
  FH_CLOSE_UNBIND,
  FH_CLOSE_CHECK,
  FH_CLOSE_ELF,
  FH_CLOSE_RELEASE
};

#pragma GCC visibility push(hidden)
int gw_host_close_transaction(void *, int (*)(void *, int));
#pragma GCC visibility pop
#endif
