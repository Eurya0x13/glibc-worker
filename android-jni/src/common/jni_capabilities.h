#ifndef GW_JNI_CAPABILITIES_H
#define GW_JNI_CAPABILITIES_H
#include <jni.h>

/* Legacy negotiation remains capped at JNI 10. Routed JDK 21 environments
 * also have the JNI 19 IsVirtualThread slot. */
#define GW_JNI_LEGACY_MAX 0x000a0000
#define GW_JNI_19 0x00130000
#define GW_JNI_21 0x00150000
#define GW_JNI_MAX_VERSION GW_JNI_21

static inline int gw_jni_known_version(jint version) {
  return version == JNI_VERSION_1_1 || version == JNI_VERSION_1_2 ||
         version == JNI_VERSION_1_4 || version == JNI_VERSION_1_6 ||
         version == 0x00010008 || version == 0x00090000 ||
         version == GW_JNI_LEGACY_MAX || version == GW_JNI_19 ||
         version == 0x00140000 || version == GW_JNI_21;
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
