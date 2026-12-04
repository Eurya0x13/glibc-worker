#ifndef GW_CATALOG_CARRIER_LIFECYCLE_H
#define GW_CATALOG_CARRIER_LIFECYCLE_H
#include "borrowed_carrier.h"
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>

enum catalog_command { WAIT, ADMIT, RELEASE };

struct catalog_carrier {
  atomic_int command, reply, destructors;
  struct gw_borrowed_carrier lease;
  uintptr_t physical;
  int tid, library;
  int (*setspecific)(pthread_key_t, const void *);
  pthread_key_t key;
  uint64_t (*hash)(const void *, size_t, uint64_t);
  jlong (*compress_bound)(JNIEnv *, jclass, jlong);
};

int catalog_carrier_host(struct catalog_carrier *);
_Noreturn void catalog_carrier_owner(struct catalog_carrier *);
#endif
