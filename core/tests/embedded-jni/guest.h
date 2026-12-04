#ifndef GW_EMBEDDED_SNAPPY_GUEST_H
#define GW_EMBEDDED_SNAPPY_GUEST_H
#include <jni.h>
#include <stdint.h>

enum snappy_method {
  SNAPPY_ADDRESS_DECODE,
  SNAPPY_ADDRESS_SIZE,
  SNAPPY_ADDRESS_VALID,
  SNAPPY_ARRAY_COMPRESS,
  SNAPPY_ARRAY_DECODE,
  SNAPPY_ARRAY_SIZE,
  SNAPPY_ARRAY_VALID,
  SNAPPY_BUFFER_COMPRESS,
  SNAPPY_BUFFER_DECODE,
  SNAPPY_BUFFER_SIZE,
  SNAPPY_BUFFER_VALID,
  SNAPPY_MAX_LENGTH,
  SNAPPY_METHOD_COUNT
};

struct guest_evidence {
  int loads, finds, calls[SNAPPY_METHOD_COUNT], exceptions, tls_checks,
      finished;
  int unloads, active, peak, resident, stale, errors, load_entry;
  int owner_calls, owner_tid, owner_x18, ie_verified, le_verified;
  int dynamic_tls_verified;
};

/* One fresh process, a single workload carrier, one pinned release DSO. */
int guest_prepare(const char *loader, const char *aliases, const char *owner,
                  const char *module, const char *ie_image,
                  const char *recovery_image);
/* Borrow the coordinator's global class reference through loader shutdown. */
int guest_watch_load(JNIEnv *env, jclass payload, const char *mode);
struct worker_sample;
int guest_worker_start(JNIEnv *env, int pinned, int pthread_exit_path,
                       int async, struct worker_sample **sample, uint64_t *id);
int guest_worker_signal(void);
int guest_worker_join(void);
int guest_worker_pin_count(int expected);
struct java_signal_evidence;
struct host_wait_report;
int guest_carrier_signal(JNIEnv *, uintptr_t *, struct java_signal_evidence *);
int guest_carrier_wait(JNIEnv *, struct host_wait_report *);
int guest_carrier_compatibility(JNIEnv *);
int guest_carrier_recovery(JNIEnv *);
int guest_carrier_fault(JNIEnv *, int, uintptr_t *, int *);
/* Application entrypoints on the load carrier. The lease pins Snappy
 * through retirement, which must precede ClassLoader collection. */
int guest_carrier_signals_attach(JNIEnv *env);
int guest_carrier_signals_probe(JNIEnv *env);
int guest_carrier_close_probe(JNIEnv *env);
int guest_carrier_close_state(void);
int guest_finish_carrier(JNIEnv *env);
int guest_is_closed(void);
int guest_codec_cycle(unsigned round, int reload);
const char *guest_unload_key(void);
void guest_evidence(struct guest_evidence *out);
int guest_stop(void);
#endif
