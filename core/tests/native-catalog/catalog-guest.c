#define _GNU_SOURCE
#include "carrier-lifecycle.h"
#include <dlfcn.h>
#include <jni.h>
#include <link.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int gw_rocks_walk(const char *library, const char *directory);

/* The owner is a GNU executable, so its local-exec offset is fixed at link
 * time. */
static _Thread_local volatile int local_cell
    __attribute__((tls_model("local-exec"))) = 31;

static int run_fixed_tls(void *image) {
  struct tls_index {
    size_t module, offset;
  } index = {0};

  extern void *__tls_get_addr(struct tls_index *);
  void *(*initial_cell)(void) = dlsym(image, "initial_exec_address");
  if (!initial_cell || dlinfo(image, RTLD_DI_TLS_MODID, &index.module) ||
      !index.module) {
    return 0;
  }

  int *initial = initial_cell();
  if (!initial || initial != __tls_get_addr(&index) || initial == &local_cell ||
      *initial != 0 || local_cell != 31) {
    return 0;
  }

  *initial = 73;
  local_cell = 91;
  if (*(int *)initial_cell() != 73 || local_cell != 91) {
    return 0;
  }
  printf("FIXED_TLS owner_tid=%d ie=73 le=91\n", gettid());
  return 1;
}

static int run_sqlite(void *image) {
  /* The shipped SQLite native artifact exposes JNI, not the C SQL API. */
  return dlsym(image, "JNI_OnLoad") &&
         dlsym(image, "Java_org_sqlite_core_NativeDB__1open_1utf8") &&
         dlsym(image, "Java_org_sqlite_core_NativeDB__1exec_1utf8") &&
         dlsym(image, "Java_org_sqlite_core_NativeDB__1close");
}

static int run_lz4(void *image) {
  uint64_t (*hash)(const void *, size_t, uint64_t) = dlsym(image, "XXH64");
  return hash && hash("abc", 3, 0) == UINT64_C(0x44bc2cf5ad770999);
}

struct buffer {
  void *data;
  jlong capacity;
};

static void *direct_address(JNIEnv *env, jobject view) {
  (void)env;
  return ((struct buffer *)view)->data;
}

static jlong direct_capacity(JNIEnv *env, jobject view) {
  (void)env;
  return ((struct buffer *)view)->capacity;
}

static const struct JNINativeInterface_ direct = {
    .GetDirectBufferAddress = direct_address,
    .GetDirectBufferCapacity = direct_capacity,
};

static void *find_zstd(void *image, const char *name) {
  char symbol[128];
  int n = snprintf(symbol, sizeof symbol, "Java_com_github_luben_zstd_Zstd%s",
                   name);
  return n < 0 || (size_t)n >= sizeof symbol ? NULL : dlsym(image, symbol);
}

static int run_zstd(void *image) {
  typedef jlong (*init)(JNIEnv *, jclass);
  typedef void (*release)(JNIEnv *, jclass, jlong);
  typedef jlong (*transfer)(JNIEnv *, jclass, jlong, jobject, jint, jint,
                            jobject, jint, jint);
  init make_compressor = find_zstd(image, "CompressCtx_init");
  init make_decoder = find_zstd(image, "DecompressCtx_init");
  release delete_compressor = find_zstd(image, "CompressCtx_free");
  release delete_decoder = find_zstd(image, "DecompressCtx_free");
  transfer pack = find_zstd(image, "CompressCtx_compressDirectByteBuffer0");
  transfer unpack =
      find_zstd(image, "DecompressCtx_decompressDirectByteBuffer0");
  if (!make_compressor || !make_decoder || !delete_compressor ||
      !delete_decoder || !pack || !unpack) {
    return 0;
  }

  JNIEnv env = &direct;
  jlong encode = make_compressor(&env, NULL);
  jlong decode = make_decoder(&env, NULL);
  if (!encode || !decode) {
    if (encode) {
      delete_compressor(&env, NULL, encode);
    }
    if (decode) {
      delete_decoder(&env, NULL, decode);
    }
    return 0;
  }
  uint8_t input[4096], compressed[8192], recovered[4096];
  struct buffer input_view = {input, sizeof input};
  struct buffer compressed_view = {compressed, sizeof compressed};
  struct buffer recovered_view = {recovered, sizeof recovered};
  for (size_t i = 0; i < sizeof input; ++i) {
    input[i] = (uint8_t)(i % 17);
  }
  jlong count = pack(&env, NULL, encode, (jobject)&compressed_view, 0,
                     sizeof compressed, (jobject)&input_view, 0, sizeof input);
  int ok =
      count > 0 && count <= (jlong)sizeof compressed &&
      unpack(&env, NULL, decode, (jobject)&recovered_view, 0, sizeof recovered,
             (jobject)&compressed_view, 0, (jint)count) == sizeof input &&
      !memcmp(input, recovered, sizeof input);

  delete_compressor(&env, NULL, encode);
  delete_decoder(&env, NULL, decode);
  return ok;
}

static int run_snappy(void *image) {
  jlong (*decode)(JNIEnv *, jobject, jlong, jlong, jlong) =
      dlsym(image, "Java_org_xerial_snappy_SnappyNative_rawUncompress__JJJ");
  uint8_t source[] = {7, 0, 'a', 22, 1, 0}, recovered[7] = {0};
  return decode &&
         decode(NULL, NULL, (jlong)(uintptr_t)source, sizeof source,
                (jlong)(uintptr_t)recovered) == sizeof recovered &&
         !memcmp(recovered, "aaaaaaa", sizeof recovered);
}

static int run_snappy_compression(void *image) {
  typedef jint (*transfer)(JNIEnv *, jobject, jobject, jint, jint, jobject,
                           jint);
  transfer pack = dlsym(image,
                        "Java_org_xerial_snappy_SnappyNative_rawCompress"
                        "__Ljava_nio_ByteBuffer_2IILjava_nio_ByteBuffer_2I");
  transfer unpack = dlsym(image,
                          "Java_org_xerial_snappy_SnappyNative_rawUncompress"
                          "__Ljava_nio_ByteBuffer_2IILjava_nio_ByteBuffer_2I");
  if (!pack || !unpack) {
    return 0;
  }
  unsigned char input[257], compressed[512], recovered[257];
  for (size_t i = 0; i < sizeof input; ++i) {
    input[i] = (unsigned char)(i + 7);
  }

  JNIEnv env = &direct;
  struct buffer source = {input, sizeof input};
  struct buffer packed = {compressed, sizeof compressed};
  struct buffer output = {recovered, sizeof recovered};
  jint size =
      pack(&env, NULL, (jobject)&source, 0, sizeof input, (jobject)&packed, 0);
  return size > 0 && (size_t)size <= sizeof compressed &&
         unpack(&env, NULL, (jobject)&packed, 0, size, (jobject)&output, 0) ==
             sizeof recovered &&
         !memcmp(input, recovered, sizeof input);
}

static int exercise(const char *name) {
  if (!strcmp(name, "rocksdb")) {
    char folder[] = "rocks-XXXXXX";
    return mkdtemp(folder) && !gw_rocks_walk("./rocksdb.so", folder);
  }

  char library[32];
  int size = snprintf(library, sizeof library, "./%s.so", name);
  if (size < 0 || (size_t)size >= sizeof library) {
    return 0;
  }
  void *image = dlopen(library, RTLD_NOW | RTLD_LOCAL);
  if (!image) {
    fprintf(stderr, "%s\n", dlerror());
    return 0;
  }

  int ok = 0;
  if (!strcmp(name, "sqlite")) {
    ok = run_sqlite(image);
  } else if (!strcmp(name, "lz4")) {
    ok = run_lz4(image);
  } else if (!strcmp(name, "zstd")) {
    ok = run_zstd(image);
  } else if (!strcmp(name, "snappy")) {
    ok = run_snappy(image) && run_snappy_compression(image);
  } else if (!strcmp(name, "fixed-tls")) {
    ok = run_fixed_tls(image);
  }
  return dlclose(image) == 0 && ok;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    return 2;
  }
  void *shared = (void *)(uintptr_t)strtoull(argv[2], NULL, 16);
  if (!strcmp(argv[1], "carrier-lifecycle")) {
    catalog_carrier_owner(shared);
  }
  _Atomic int *status = shared;
  int ok = exercise(argv[1]);
  fflush(stdout);
  fflush(stderr);
  atomic_store(status, ok ? 1 : -1);

  /* Android x86_64 filters the legacy pause syscall. */
  unsigned idle = 0;
  while (1) {
    syscall(SYS_futex, &idle, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
  }
}
