#ifndef GW_JNI_CAPABILITIES_H
#define GW_JNI_CAPABILITIES_H
#include <jni.h>
#include <stddef.h>

/* Private environments keep their historical JNI 10 ceiling. Shared
 * environments use the exact table advertised by the running HotSpot. */
#define GW_JNI_8 0x00010008
#define GW_JNI_LEGACY_MAX 0x000a0000
#define GW_JNI_19 0x00130000
#define GW_JNI_21 0x00150000
#define GW_JNI_24 0x00180000
#define GW_JNI_MAX_VERSION GW_JNI_24

/* Counts include the four reserved entries. GetVersion reports the JNI
 * revision (1.8, 10, 21 or 24), not necessarily the Java release number. */
enum {
  GW_JNI_SLOT_MODULE = 233,
  GW_JNI_SLOT_VIRTUAL = 234,
  GW_JNI_SLOT_UTF_LENGTH_LONG = 235,
  GW_JNI_MAX_SLOTS = GW_JNI_SLOT_UTF_LENGTH_LONG + 1
};

static inline size_t gw_jni_routed_slots(jint host_version) {
  switch (host_version) {
  case GW_JNI_8:
    return GW_JNI_SLOT_MODULE;
  case GW_JNI_LEGACY_MAX:
    return GW_JNI_SLOT_VIRTUAL;
  case GW_JNI_21:
    return GW_JNI_SLOT_UTF_LENGTH_LONG;
  case GW_JNI_24:
    return GW_JNI_MAX_SLOTS;
  default:
    return 0;
  }
}

static inline int gw_jni_known_version(jint version) {
  return version == JNI_VERSION_1_1 || version == JNI_VERSION_1_2 ||
         version == JNI_VERSION_1_4 || version == JNI_VERSION_1_6 ||
         version == GW_JNI_8 || version == 0x00090000 ||
         version == GW_JNI_LEGACY_MAX || version == GW_JNI_19 ||
         version == 0x00140000 || version == GW_JNI_21 ||
         version == GW_JNI_24;
}

static inline jint gw_jni_negotiate(jint host_version) {
  if (host_version > GW_JNI_LEGACY_MAX) {
    return GW_JNI_LEGACY_MAX;
  }
  return gw_jni_known_version(host_version) ? host_version : 0;
}

static inline int gw_jni_accepts(jint capability, jint requested) {
  return capability && requested <= capability &&
         gw_jni_known_version(requested);
}
#endif
