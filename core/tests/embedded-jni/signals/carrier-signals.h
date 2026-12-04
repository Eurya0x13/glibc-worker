#ifndef GW_EMBEDDED_SIGNAL_BROKER_H
#define GW_EMBEDDED_SIGNAL_BROKER_H
#include "borrowed-signal-broker.h"

struct gw_signal_target;
struct session;

int embedded_signals_start(void);
int embedded_carrier_signal_open(struct session *);
int embedded_carrier_signal_send(struct session *);
int embedded_carrier_signal_close(void);
int embedded_carrier_fault_open(struct session *);
int embedded_carrier_fault_close(void);

#endif
