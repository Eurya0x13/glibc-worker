#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Standalone GNU pthread control, with the original DSO's JNI exports and a
 * trivial test JNI array provider. No HotSpot or logical carrier is present. */
static jlong (*create)(JNIEnv *, jclass, jlong);
static void (*update)(JNIEnv *, jclass, jlong, jbyteArray, jint, jint);
static jlong (*digest)(JNIEnv *, jclass, jlong);
static void (*release)(JNIEnv *, jclass, jlong);

static void *JNICALL acquire(JNIEnv *env, jarray array, jboolean *copy) {
  (void)env;
  (void)copy;
  return array;
}

static void JNICALL relinquish(JNIEnv *env, jarray array, void *data,
                               jint mode) {
  (void)env;
  (void)array;
  (void)data;
  (void)mode;
}

static void *check(void *unused) {
  (void)unused;
  const struct JNINativeInterface_ functions = {
      .GetPrimitiveArrayCritical = acquire,
      .ReleasePrimitiveArrayCritical = relinquish};
  JNIEnv env = &functions;
  jbyte data[103];
  memset(data, 0x5a, sizeof data);
  for (int i = 0; i < 97; i++) {
    data[3 + i] = (jbyte)(17 * i + 3);
  }

  int record[6];
  volatile int *cell = &errno;
  *cell = 197;
  record[0] = *cell;
  jlong state = create(&env, NULL, INT64_C(0x0123456789abcdef));
  record[1] = *cell;
  if (!state) {
    return (void *)1;
  }
  update(&env, NULL, state, (jbyteArray)data, 3, 37);
  record[2] = *cell;
  update(&env, NULL, state, (jbyteArray)data, 40, 60);
  record[3] = *cell;
  jlong hash = digest(&env, NULL, state);
  record[4] = *cell;
  release(&env, NULL, state);
  record[5] = *cell;

  printf("GNU_NATIVE_STREAM digest=%016llx errno=%d,%d,%d,%d,%d,%d\n",
         (unsigned long long)hash, record[0], record[1], record[2], record[3],
         record[4], record[5]);
  return (void *)(uintptr_t)((uint64_t)hash != UINT64_C(0xdfbf8c98fd3fd3d0));
}

int main(int argc, char **argv) {
  if (argc != 2 && (argc != 3 || strcmp(argv[2], "owner"))) {
    return 2;
  }
  void *module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    fprintf(stderr, "dlopen: %s\n", dlerror());
    return 1;
  }
  create = dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1init");
  update = dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1update");
  digest = dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1digest");
  release = dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1free");
  if (!create || !update || !digest || !release) {
    return 1;
  }
  if (argc == 3) {
    return check(NULL) != NULL;
  }
  pthread_t thread;
  void *result;
  int rc = pthread_create(&thread, NULL, check, NULL);
  if (rc) {
    fprintf(stderr, "GNU pthread_create: %s (%d)\n", strerror(rc), rc);
    return 1;
  }
  rc = pthread_join(thread, &result);
  if (rc) {
    fprintf(stderr, "GNU pthread_join: %s (%d)\n", strerror(rc), rc);
    return 1;
  }
  return result != NULL;
}
