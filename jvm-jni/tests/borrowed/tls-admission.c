/* Model the two LLVM/GNU C++ destructor call paths at the ELF boundary.
   The VM should never invoke these lifecycle methods in borrowed mode. */
#include <jni.h>
#include <stddef.h>

#ifndef GW_TLS_ADMISSION_PARENT
extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);

static void destroy(void *value) {
  (void)value;
}

JNIEXPORT int test_tls_destructor_import(void) {
  return __cxa_thread_atexit_impl(destroy, NULL, NULL);
}
#else
extern int test_tls_destructor_import(void);
#endif

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
  (void)vm;
  (void)reserved;

#ifdef GW_TLS_ADMISSION_PARENT
  if (reserved) {
    return test_tls_destructor_import();
  }
#endif
  return JNI_VERSION_1_6;
}
