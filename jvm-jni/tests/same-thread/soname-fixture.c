#include <jni.h>

JNIEXPORT jlong JNICALL Java_SystemLoadFixture_echo(JNIEnv *env, jclass cls,
                                                    jlong value) {
  (void)env;
  (void)cls;
  return value + 7;
}
