#ifndef GW_EMBEDDED_HOST_CARRIER_SIGNAL_H
#define GW_EMBEDDED_HOST_CARRIER_SIGNAL_H
#include "../../snappy-art/session.h"
#include "host-wait-probe.h"
#include "java-signal-window.h"

struct sigaction;
int host_carrier_disposition(int, const struct sigaction *, struct sigaction *);

/* Only the admitted carrier may open or retire this lease. The caller
 * serializes sends against retirement and holds its Guest module pin. */
int host_carrier_broker_open(struct carrier_signal_sample *,
                             int (*)(enum request));
int host_carrier_broker_close(struct carrier_signal_sample *,
                              int (*)(enum request));

int host_carrier_signal(struct carrier_signal_sample *, int (*)(enum request),
                        JNIEnv *, struct java_signal_evidence *);
int host_carrier_wait(struct carrier_signal_sample *, int (*)(enum request),
                      JNIEnv *, struct host_wait_report *);
int host_carrier_compatibility(struct session *, int (*)(enum request),
                               JNIEnv *, int *expected_errno);
int host_carrier_close_probe(struct carrier_signal_sample *,
                             int (*)(enum request));
int host_carrier_compatibility_cases(struct carrier_signal_sample *,
                                     int (*)(enum request));
int host_carrier_process_batch(struct carrier_signal_sample *,
                               int (*)(enum request));

#endif
