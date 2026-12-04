#define _GNU_SOURCE
#include <dlfcn.h>
#include <jni.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define VALID Java_org_xerial_snappy_SnappyNative_isValidCompressedBuffer__JJJ
#define SIZE Java_org_xerial_snappy_SnappyNative_uncompressedLength__JJ
#define DECODE Java_org_xerial_snappy_SnappyNative_rawUncompress__JJJ
extern jboolean VALID(JNIEnv *, jobject, jlong, jlong, jlong);
extern jlong SIZE(JNIEnv *, jobject, jlong, jlong);
extern jlong DECODE(JNIEnv *, jobject, jlong, jlong, jlong);
extern unsigned char *via_desc(void);
extern int tls_visit(void (*hold)(void));

/* No JVM calls occur on these three fixed exports for valid non-null
   addresses and successful decode, or when VALID reports malformed bytes.
   The desktop oracle runs the raw decode failure with a genuine JNIEnv. */
#define CHECK(x)                                                 \
  do {                                                           \
    if (!(x)) {                                                  \
      static const char msg[] = "snappy check failed: " #x "\n"; \
      syscall(SYS_write, STDERR_FILENO, msg, sizeof msg - 1);    \
      _exit(78);                                                 \
    }                                                            \
  } while (0)

static _Atomic unsigned calls;
static void *mod_base;

enum { GUARD = 16, OUTPUT = 256 };

static uintptr_t platform_register(void) {
  uintptr_t raw;
  __asm__ volatile("mov %0, x18" : "=r"(raw));
  return raw;
}

/* The input is framed by local padding; the real wrapper receives the base
   and a nonzero offset for validation. Only valid inputs enter DECODE. */
static void check_block(const unsigned char *base, size_t offset, size_t size,
                        const unsigned char *expected, size_t count) {
  const jlong start = (jlong)(uintptr_t)(base + offset);
  unsigned char out[GUARD + OUTPUT + GUARD];
  memset(out, 0xa5, sizeof out);

  CHECK(VALID(NULL, NULL, (jlong)(uintptr_t)base, offset, size) == JNI_TRUE);
  CHECK(SIZE(NULL, NULL, start, size) == (jlong)count);
  CHECK(DECODE(NULL, NULL, start, size, (jlong)(uintptr_t)(out + GUARD)) ==
        (jlong)count);
  CHECK(!memcmp(out + GUARD, expected, count));
  for (size_t i = 0; i < sizeof out; i++) {
    if (i < GUARD || i >= GUARD + count) {
      CHECK(out[i] == 0xa5);
    }
  }
}

static void check_inputs(unsigned int marker) {
  const unsigned char empty[] = {0xcc, 0};
  check_block(empty, 1, 1, empty, 0);

  /* 199-byte output: one literal, three 64-byte overlapping copies using
     offset 3, another copy of 3, then the terminating literal. */
  const unsigned char copies[] = {0xcc, 0xcd, 199, 1,   8, 'a', 'b', 'c',
                                  254,  3,    0,   254, 3, 0,   254, 3,
                                  0,    10,   3,   0,   0, '!'};
  unsigned char expected[OUTPUT];
  for (int n = 0; n < 198; n++) {
    expected[n] = (unsigned char)('a' + n % 3);
  }
  expected[198] = '!';
  check_block(copies, 2, sizeof copies - 2, expected, 199);

  /* A complete length prefix still reports 199 for a truncated body.
     The validator must reject it before a caller relies on this length. */
  CHECK(SIZE(NULL, NULL, (jlong)(uintptr_t)(copies + 2), sizeof copies - 3) ==
        199);
  CHECK(VALID(NULL, NULL, (jlong)(uintptr_t)copies, 2, sizeof copies - 3) ==
        JNI_FALSE);
  const unsigned char short_prefix[] = {0x80};
  CHECK(VALID(NULL, NULL, (jlong)(uintptr_t)short_prefix, 0, 1) == JNI_FALSE);

  /* A two-byte varint and an extended literal length, different on each
     thread. Check the independently generated expected output byte by byte. */
  unsigned char literal[5 + OUTPUT] = {0xcc, 0x80, 2, 0xf0, 0xff};
  for (int i = 0; i < OUTPUT; i++) {
    expected[i] = (unsigned char)(i * 11 + marker);
    literal[5 + i] = expected[i];
  }
  check_block(literal, 1, sizeof literal - 1, expected, sizeof expected);
}

__attribute__((constructor)) static void owner_control(void) {
  Dl_info info;
  CHECK(dladdr((void *)DECODE, &info) && info.dli_fbase &&
        strstr(info.dli_fname, "libtrial_snappy.so"));
  mod_base = info.dli_fbase;
  check_inputs(17);
}

int visit(void (*hold)(void)) {
  unsigned int marker = via_desc()[0];
  CHECK(marker == 90 || marker == 91);
  uintptr_t x18 = platform_register();
  check_inputs(marker);
  CHECK(platform_register() == x18);
  atomic_fetch_add(&calls, 1);
  return tls_visit(hold);
}

__attribute__((destructor)) static void report(void) {
  CHECK(atomic_load(&calls) == 2);
  printf("snappy base=%p owner=1 carriers=2 good_per_call=3 bad_per_call=2\n",
         mod_base);
  fflush(stdout);
}
