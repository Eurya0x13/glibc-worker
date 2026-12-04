#ifndef GW_EMBEDDED_SIGNAL_BROKER_H
#define GW_EMBEDDED_SIGNAL_BROKER_H
#include <stdint.h>

struct gw_signal_target;
struct session;

int embedded_signals_start(void);
int embedded_signals_stop(void);
int embedded_signal_prepare(void *, uint64_t, struct gw_signal_target **);
void embedded_signal_complete(struct gw_signal_target *, int);
void embedded_signal_enter(struct gw_signal_target *);
void embedded_signal_leave(struct gw_signal_target *);
int embedded_carrier_signal_open(struct session *);
int embedded_carrier_signal_send(struct session *);
int embedded_carrier_signal_close(void);
int embedded_carrier_fault_open(struct session *);
int embedded_carrier_fault_close(void);

#endif
