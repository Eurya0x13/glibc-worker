#ifndef GW_JNI_LAYOUT_H
#define GW_JNI_LAYOUT_H
#include <stdint.h>

#define GW_JNI_MAX_ARGS 255
#define GW_JNI_DESCRIPTOR_MAX 65535
#define GW_JNI_REGISTRATION_MAX 65535

struct gw_jni_plan {
  uint32_t hash;
  uint16_t count;
  char result;
  char types[GW_JNI_MAX_ARGS];
};

enum gw_jni_parse_status { GW_JNI_VALID, GW_JNI_INVALID, GW_JNI_CAPACITY };

#pragma GCC visibility push(hidden)
int gw_jni_parse(const char *, struct gw_jni_plan *);
#pragma GCC visibility pop
#endif
