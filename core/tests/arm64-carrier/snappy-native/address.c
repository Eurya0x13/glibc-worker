#include <jni.h>
#include <stdint.h>

JNIEXPORT jlong JNICALL Java_DesktopOracle_address(JNIEnv *env, jclass type,
                                                   jobject buffer) {
  (void)type;
  return (jlong)(uintptr_t)(*env)->GetDirectBufferAddress(env, buffer);
}
