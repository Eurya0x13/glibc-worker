/* Deliberately absent from the GNU image catalog. This method must resolve
   in the same ClassLoader as the Guest natives, using the platform VM. */
#include <jni.h>
#include <unistd.h>

static JavaVM *loaded;

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
  (void)reserved;
  if (loaded) {
    return JNI_ERR;
  }
  loaded = vm;
  return JNI_VERSION_1_6;
}

JNIEXPORT jint JNICALL Java_probe_borrowed_NativeMethods_hostOnly(JNIEnv *env,
                                                                  jclass type) {
  (void)type;
  JavaVM *vm = NULL;
  return (*env)->GetJavaVM(env, &vm) == JNI_OK && vm == loaded ? gettid() : -1;
}
