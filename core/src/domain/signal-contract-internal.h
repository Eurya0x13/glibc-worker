#ifndef GW_SIGNAL_CONTRACT_INTERNAL_H
#define GW_SIGNAL_CONTRACT_INTERNAL_H

#include <signal.h>

int gw_signal_fault_number(int);
int gw_signal_sync_fault(int number, int code);
_Noreturn void gw_signal_default_fault(int number);
int gw_host_fault_chain_claim(int number, siginfo_t *, void *);

#endif
