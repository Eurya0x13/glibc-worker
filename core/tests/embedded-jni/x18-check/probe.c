#define _GNU_SOURCE
#include <dlfcn.h>
#include <jni.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if !defined(__aarch64__) || defined(__ANDROID__) || !defined(__GLIBC__)
#error This register probe requires the AArch64 GNU/Linux ABI under QEMU
#endif

static const uintptr_t sentinel = 0x1234abcd;

enum form { ARRAY, DIRECT };

struct observations {
  unsigned allocations, frees, pins, releases, addresses;
  size_t allocated_bytes;
};

static struct observations seen;
static volatile int counting;
extern void *__libc_malloc(size_t);
extern void __libc_free(void *);

/* The executable exports these symbols in its own GNU loader namespace. Only
 * calls while the release JNI entry is on-stack count towards the result. */
void *malloc(size_t bytes) {
  if (counting) {
    ++seen.allocations;
    seen.allocated_bytes += bytes;
  }
  return __libc_malloc(bytes);
}

void free(void *p) {
  if (counting) {
    ++seen.frees;
  }
  __libc_free(p);
}

static void *JNICALL pin(JNIEnv *env, jarray data, jboolean *copied) {
  (void)env;
  ++seen.pins;
  if (copied) {
    *copied = JNI_FALSE;
  }
  return (void *)data;
}

static void JNICALL release(JNIEnv *env, jarray array, void *data, jint mode) {
  (void)env;
  (void)array;
  (void)data;
  (void)mode;
  ++seen.releases;
}

static void *JNICALL address(JNIEnv *env, jobject data) {
  (void)env;
  ++seen.addresses;
  return (void *)data;
}

static const struct JNINativeInterface_ functions = {
    .GetPrimitiveArrayCritical = pin,
    .ReleasePrimitiveArrayCritical = release,
    .GetDirectBufferAddress = address};

typedef jint(JNICALL *transfer)(JNIEnv *, jobject, jobject, jint, jint, jobject,
                                jint);

static transfer resolve(void *module, enum form form, const char *method) {
  const char *type =
      form == ARRAY ? "Ljava_lang_Object_2" : "Ljava_nio_ByteBuffer_2";
  char name[128];
  int n = snprintf(name, sizeof name,
                   "Java_org_xerial_snappy_SnappyNative_%s__%sII%sI", method,
                   type, type);
  return n > 0 && (size_t)n < sizeof name ? dlsym(module, name) : NULL;
}

static int sample(transfer fn, enum form form, const char *phase, int bytes,
                  unsigned char *src, int size, unsigned char *dst,
                  int capacity, int expect_changed, unsigned allocations,
                  int *written) {
  JNIEnv methods = &functions;
  uintptr_t before, after;
  memset(&seen, 0, sizeof seen);

  /* No intervening Host calls between writing x18 and invoking the DSO.
   * The driver itself was compiled with -ffixed-x18. */
  __asm__ volatile("mov %0, x18" : "=r"(before));
  __asm__ volatile("mov x18, %0" : : "r"(sentinel) : "memory");
  counting = 1;
  int result = fn(&methods, NULL, (jobject)src, 1, size, (jobject)dst, 1);
  __asm__ volatile("mov %0, x18" : "=r"(after) : : "memory");
  counting = 0;
  __asm__ volatile("mov x18, %0" : : "r"(before) : "memory");

  printf(
      "%s %s input=%d result=%d x18=0x%lx malloc=%u free=%u allocated=%zu "
      "pins=%u releases=%u direct=%u\n",
      form == ARRAY ? "array" : "direct", phase, bytes, result,
      (unsigned long)after, seen.allocations, seen.frees, seen.allocated_bytes,
      seen.pins, seen.releases, seen.addresses);

  *written = result;
  return result > 0 && result < capacity &&
         (after != sentinel) == expect_changed &&
         seen.allocations == allocations && seen.frees == allocations &&
         seen.pins == (form == ARRAY ? 2u : 0u) && seen.releases == seen.pins &&
         seen.addresses == (form == DIRECT ? 2u : 0u);
}

static int check(void *module, enum form form, int bytes) {
  transfer pack = resolve(module, form, "rawCompress");
  transfer unpack = resolve(module, form, "rawUncompress");
  unsigned char src[258] = {0}, compressed[400] = {0}, dst[258] = {0};
  if (!pack || !unpack || bytes > 257) {
    return 0;
  }
  if (bytes == 7) {
    memcpy(src + 1, "Snappy!", 7);
  } else {
    for (int i = 0; i < bytes; ++i) {
      src[i + 1] = (unsigned char)(i + 7);
    }
  }

  int encoded, decoded;
  return sample(pack, form, "compress", bytes, src, bytes, compressed,
                sizeof compressed, bytes == 257, 1, &encoded) &&
         sample(unpack, form, "decode", bytes, compressed, encoded, dst,
                sizeof dst, 0, 0, &decoded) &&
         decoded == bytes && !memcmp(src + 1, dst + 1, bytes);
}

int main(int argc, char **argv) {
  if (argc != 2) {
    return 2;
  }
  void *module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    fprintf(stderr, "%s\n", dlerror());
    return 1;
  }
  for (int i = ARRAY; i <= DIRECT; ++i) {
    if (!check(module, i, 7) || !check(module, i, 257)) {
      return 1;
    }
  }
  return dlclose(module) != 0;
}
