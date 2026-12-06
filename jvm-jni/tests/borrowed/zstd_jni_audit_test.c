/* Verify critical-section tracing without a JVM or an Android device. */
#define _GNU_SOURCE
#include <jni.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
  void *dst;
  size_t size, pos;
} ZSTD_outBuffer;

typedef struct {
  const void *src;
  size_t size, pos;
} ZSTD_inBuffer;

#include "zstd_jni_audit.h"

struct fake_array {
  unsigned char bytes[64];
};

static int pins;

static jsize JNICALL length(JNIEnv *env, jarray array) {
  (void)env;
  (void)array;
  if (pins) {
    _exit(40);
  }
  return 64;
}

static void *JNICALL pin(JNIEnv *env, jarray array, jboolean *copy) {
  (void)env;
  ++pins;
  *copy = JNI_TRUE;
  return ((struct fake_array *)array)->bytes;
}

static void JNICALL unpin(JNIEnv *env, jarray array, void *address, jint mode) {
  (void)env;
  (void)mode;
  if (!pins || address != ((struct fake_array *)array)->bytes) {
    _exit(41);
  }
  --pins;
}
static const struct JNINativeInterface_ table = {
    .GetArrayLength = length,
    .GetPrimitiveArrayCritical = pin,
    .ReleasePrimitiveArrayCritical = unpin,
};

static void no_log(int fd) {
  char byte;
  if (read(fd, &byte, 1) != -1 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
    _exit(42);
  }
}

static void scenario(int kind) {
  int pipefd[2];
  if (pipe2(pipefd, O_NONBLOCK) || dup2(pipefd[1], 2) < 0) {
    _exit(43);
  }
  close(pipefd[1]);
  if (kind >= 5 && setenv("GW_ZSTD_JNI_GUARDED_COPY", "1", 1)) {
    _exit(45);
  }
  JNIEnv iface = &table;
  JNIEnv *env = &iface;
  struct fake_array dst = {{0}}, src = {{0}};
  struct zj_trace t = zj_init(env, "test", (jarray)&dst, (jarray)&src);
  void *d = zj_pin(&t, env, &t.dst);
  void *s = zj_pin(&t, env, &t.src);
  ZSTD_outBuffer out = {t.dst.work, kind == 2 ? 65u : 64u, 3};
  ZSTD_inBuffer in = {t.src.work, 64, 5};
  zj_before(&t, &out, &in);
  no_log(pipefd[0]);
  if (kind != 2) {
    out.pos = 8;
    in.pos = 10;
    if (kind >= 5) {
      ((unsigned char *)out.dst)[2] = 0x5a;
    }
    if (kind == 6) {
      t.dst.work[t.dst.length] ^= 1;
    }
    if (kind == 3) {
      out.dst = (void *)((uintptr_t)out.dst ^ UINT64_C(0x0100000000000000));
    }
    zj_after(&t, &out, &in, 0);
    if (kind == 5 && dst.bytes[2] != 0x5a) {
      _exit(46);
    }
  }
  zj_unpin(
      &t, env, &t.src, (jarray)&src,
      kind == 1 ? (void *)((uintptr_t)s ^ UINT64_C(0x0100000000000000)) : s,
      JNI_ABORT);
  no_log(pipefd[0]);
  zj_unpin(&t, env, &t.dst, (jarray)&dst, d, 0);
  char log[4096];
  if (pins || read(pipefd[0], log, sizeof log) <= 0) {
    _exit(44);
  }
  if (kind == 4) {
    zj_direct("test", "dst", 1, (jobject)&dst, (uintptr_t)d,
              (uintptr_t)d ^ UINT64_C(0x0100000000000000), 64, 64, 0, 0);
  }
}

int main(void) {
  struct rlimit no_core = {0, 0};
  setrlimit(RLIMIT_CORE, &no_core);
  for (int kind = 0; kind <= 6; ++kind) {
    pid_t child = fork();
    if (child < 0) {
      return 1;
    }
    if (!child) {
      scenario(kind);
      _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child) {
      return 1;
    }
    if (((kind == 0 || kind == 5) &&
         (!WIFEXITED(status) || WEXITSTATUS(status))) ||
        (kind != 0 && kind != 5 &&
         (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT))) {
      fprintf(stderr, "scenario %d unexpected status=%d\n", kind, status);
      return 1;
    }
  }
  puts(
      "JNI audit: raw/copy, deferred logging, safe release, bounds, tag and "
      "guard checks passed");
  return 0;
}
