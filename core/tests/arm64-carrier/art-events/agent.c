#include <jni.h>

// Attaching a JVMTI agent enables ART's tooling plugin in this debug APK.
// The app obtains its own JVMTI environment through its existing JavaVM.
JNIEXPORT jint JNICALL Agent_OnAttach(JavaVM *vm, char *options,
                                      void *reserved) {
  (void)vm;
  (void)options;
  (void)reserved;
  return JNI_OK;
}
