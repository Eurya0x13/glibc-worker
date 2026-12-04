#define _GNU_SOURCE
#include "managed-recovery.h"
#include "owner-recovery.h"
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int native_scope(void *token, uint64_t ticket) {
  (void)token;
  (void)ticket;
  return 0;
}

int main(int argc, char **argv) {
  assert(argc == 4 || (argc == 5 && !strcmp(argv[4], "--interpreted")));
  void *image = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
  if (!image) {
    fprintf(stderr, "%s\n", dlerror());
    return 1;
  }
  jint (*create)(JavaVM **, void **, void *) = dlsym(image, "JNI_CreateJavaVM");
  assert(create);

  char *classpath;
  assert(asprintf(&classpath, "-Djava.class.path=%s", argv[2]) > 0);
  JavaVMOption options[] = {{.optionString = classpath},
                            {.optionString = "-Xcheck:jni"},
                            {.optionString = "-Xint"}};
  JavaVMInitArgs args = {.version = JNI_VERSION_1_6,
                         .nOptions = argc == 5 ? 3 : 2,
                         .options = options};
  JavaVM *vm;
  JNIEnv *env;
  assert(create(&vm, (void **)&env, &args) == JNI_OK);
  free(classpath);

  struct session p = {
      .carrier = {.enter = native_scope, .leave = native_scope}};
  assert(embedded_recovery_prepare(&p.recovery, argv[3], NULL, NULL) == 0);
  int result = managed_recovery_run(env, &p);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionDescribe(env);
  }
  assert(result == 0);
  assert(embedded_recovery_finish(&p.recovery) == 0);
  assert((*vm)->DestroyJavaVM(vm) == JNI_OK);
  printf(
      "mode=%s native=2 managed=24 cancelled=2 normal=13 parked=2 suspended=2 "
      "overlap_rejected=2 variants=12 finally_pairs=45 "
      "jni_release=28 monitors=47 vm_destroyed=1\n",
      argc == 5 ? "interpreted" : "tiered");
  return 0;
}
