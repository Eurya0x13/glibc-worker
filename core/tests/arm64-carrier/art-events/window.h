#ifndef GW_TEST_ART_WINDOW_H
#define GW_TEST_ART_WINDOW_H
#include <stdatomic.h>
#include <stdint.h>

struct art_window {
  _Atomic uint64_t progress;
  _Atomic int release;
  _Atomic int callback_pending;
  uintptr_t begin, end;
  int enabled, tls_before_java, tls_after_java;
};
#endif
