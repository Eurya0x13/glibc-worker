#ifndef GW_TLS_LEASE_H
#define GW_TLS_LEASE_H
#include <stdint.h>

#pragma GCC visibility push(hidden)
int gw_tls_match_lease(uintptr_t, uintptr_t, uint64_t, uint64_t);
int gw_tls_match_epoch(uint64_t, uint64_t);
#pragma GCC visibility pop
#endif
