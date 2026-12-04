#ifndef GW_TEST_PLATFORM_STATE_H
#define GW_TEST_PLATFORM_STATE_H
#include <stdint.h>

static inline uintptr_t platform_state(void) {
#if defined(__aarch64__)
  uintptr_t value;
  __asm__ volatile("mov %0, x18" : "=r"(value) : : "memory");
  return value;
#else
  return (uintptr_t)__builtin_thread_pointer();
#endif
}
#endif
