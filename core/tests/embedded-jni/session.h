#ifndef GW_SNAPPY_ART_SESSION_H
#define GW_SNAPPY_ART_SESSION_H
#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include "borrowed-recovery.h"
#include "borrowed_carrier.h"

enum request {
  IDLE,
  OPEN,
  FIND,
  CLOSE,
  STOP,
  TRANSFER,
  ZSTD_CALL,
  CHECK_FIXED_TLS,
  CARRIER_SIGNAL_OPEN,
  CARRIER_SIGNAL_SEND,
  CARRIER_IO_RELEASE,
  CARRIER_SIGNAL_CLOSE,
  CARRIER_FAULT_OPEN,
  CARRIER_FAULT_CLOSE,
  WORKER_START,
  WORKER_SIGNAL,
  WORKER_JOIN
};

enum worker_phase {
  WORKER_WAITING = 1,
  WORKER_ASYNC_READY,
  WORKER_CALL,
  WORKER_REPLY,
  WORKER_DONE
};

enum {
  WORKER_INPUT = 41,
  WORKER_RESULT = 83,
  WORKER_NOTIFICATION = 60,
  CARRIER_QUEUED_SIGNAL = 40
};

struct worker_sample {
  _Atomic int phase, resume;
  int keep_image, pid, tid, value, reply, error;
  _Atomic int destructor, directed_signal;
  int exit_with_pthread, async_signal;
};

struct worker_pin_request {
  uint64_t module;
  int release;
  _Atomic int reply;
};

enum { CARRIER_ARMED = 1, CARRIER_DELIVERED, CARRIER_FAILED };

struct carrier_io_case_state;

struct carrier_signal_sample {
  _Atomic int phase;
  uintptr_t begin, end, pc;
  int tid, java;
  int (*hide_host_wait)(void *);
  _Atomic int wait_entered, wait_hidden, wait_failed;
  unsigned wait_calls;
  int compatibility, number, packet_value;
  _Atomic unsigned delivered, native_jumps, rejected_contexts;
  _Atomic unsigned process_delivered;
  int process_batch;
  _Atomic int close_gate;
  int (*bind)(void);
  int (*unbind)(void);
  int (*run_io)(struct carrier_io_case_state *);
  int (*finish_io)(struct carrier_io_case_state *);
  struct carrier_io_case_state *io;
};

struct carrier_fault_sample {
  uintptr_t pc, resume;
  long (*access)(const void *);
  int (*dispatch)(int, void *, void *);
  void *address;
  _Atomic int handled;
  int number, code, injected;
};

struct recovery_endpoint {
  struct gw_borrowed_recovery_ops ops;
  void *image, *outer, *inner;
};

/* The caller owns these buffers until the owner acknowledges the request.
 * No Java reference or JVM JNIEnv crosses this boundary. */
struct snappy_transfer {
  void *entry, *input, *output;
  int length, array;
  int count, exception, tid, x18_changed;
};

enum release_codec { CODEC_NONE, CODEC_ZSTD, CODEC_LZ4 };

struct zstd_call {
  void *entry;
  int64_t dst, dst_size, src, src_size, result;
  int compress, level, checksum, tid;
};

enum {
  TLS_MODEL_GD,
  TLS_MODEL_STATIC_DESC,
  TLS_MODEL_DYNAMIC_DESC,
  TLS_MODELS,
  TLS_INITIAL_VALUE = 149,
  TLS_OWNER_VALUE = 271,
  TLS_CARRIER_VALUE = 589,
};

struct tls_probe {
  int *(*address)(void);
  int *owner_address;
};

struct session {
  _Atomic int ready, request, complete;
  char owner_error[256];
  char symbol[128];
  void *entry;
  int resident;
  char module[PATH_MAX];
  int tid;
  uintptr_t physical;
  struct gw_borrowed_carrier carrier;
  char ie_image[PATH_MAX];
  char recovery_image[PATH_MAX];
  int ie_verified, le_verified;
  int dynamic_tls_verified;
  struct tls_probe tls[TLS_MODELS];
  struct snappy_transfer transfer;
  struct zstd_call zstd_call;
  enum release_codec codec;
  struct carrier_signal_sample carrier_signal;
  struct carrier_fault_sample carrier_fault;
  struct recovery_endpoint recovery;
  struct worker_sample worker;
  uint64_t worker_module;
  _Atomic(struct worker_pin_request *) worker_pin;
  int worker_mode;
};
#endif
