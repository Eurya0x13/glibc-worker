#define _GNU_SOURCE
#include "sdk.h"
#include "loader_image.h"
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

extern long launch_guest(unsigned long, void *, void *);
static struct session p;
static JNIEnv *calling_env;
static pthread_t host_self;
static _Thread_local volatile int host_marker;
static int steps;
static const int guest_marker = 7019;

static int boot(const char *dir, const char *aliases) {
  char ld[PATH_MAX], owner[PATH_MAX], addr[32];
  if (snprintf(ld, sizeof ld, "%s/libtrial_loader.so", dir) >= (int)sizeof ld ||
      snprintf(owner, sizeof owner, "%s/libtrial_service.so", dir) >=
          (int)sizeof owner ||
      snprintf(p.module, sizeof p.module, "%s/libtrial_snappy.so", dir) >=
          (int)sizeof p.module) {
    return ENAMETOOLONG;
  }
  snprintf(addr, sizeof addr, "%lx", (unsigned long)&p);
  char *argv[] = {ld, "--library-path", (char *)aliases, owner, addr};
  size_t bytes = 2 * 1024 * 1024;
  void *stack = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) {
    return errno;
  }
  struct gw_bootstrap_image image = gw_bootstrap_map(ld);
  void *sp = gw_bootstrap_stack(image, stack, bytes, argv, 5);
  if (launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM,
                   sp, image.entry) <= 0) {
    return EAGAIN;
  }
  return snappy_await(&p.ready);
}

JNIEXPORT jint JNICALL Java_dev_glibcworker_snappy_Runner_begin(
    JNIEnv *env, jclass type, jstring lib, jstring path, jclass codec) {
  (void)type;
  const char *dir = (*env)->GetStringUTFChars(env, lib, NULL);
  if (!dir) {
    return ENOMEM;
  }
  const char *aliases = (*env)->GetStringUTFChars(env, path, NULL);
  p.tid = gettid();
  p.physical = (uintptr_t)__builtin_thread_pointer();
  int rc = aliases ? boot(dir, aliases) : ENOMEM;
  if (aliases) {
    (*env)->ReleaseStringUTFChars(env, path, aliases);
  }
  (*env)->ReleaseStringUTFChars(env, lib, dir);
  if (rc) {
    return rc;
  }

  rc = snappy_open(&p);
  if (rc) {
    return rc;
  }

  JNINativeMethod bindings[] = {{"rawUncompress", "(JJJ)J", p.decode},
                                {"uncompressedLength", "(JJ)J", p.size},
                                {"isValidCompressedBuffer", "(JJJ)Z", p.valid}};
  if ((*env)->RegisterNatives(env, codec, bindings, 3) != JNI_OK) {
    return snappy_quarantine(EPROTO);
  }
  rc = p.enter(p.token, p.ticket);
  if (!rc) {
    host_self = pthread_self();
    host_marker = 413;
    calling_env = env;
    *p.guest_errno() = guest_marker;
  }
  return rc ? snappy_quarantine(rc) : 0;
}

static int identities(JNIEnv *env) {
  if (env != calling_env || p.tid != gettid() ||
      !pthread_equal(pthread_self(), host_self) || host_marker != 413 ||
      p.physical != (uintptr_t)__builtin_thread_pointer()) {
    return EXDEV;
  }
  uintptr_t before, after;
  __asm__ volatile("mov %0, x18" : "=r"(before));
  int *cell = p.guest_errno();
  uintptr_t self = p.self();
  __asm__ volatile("mov %0, x18" : "=r"(after));
  return before == after && self == (uintptr_t)p.token &&
                 (uintptr_t)cell == p.logical + p.errno_offset &&
                 cell != &errno && *cell == guest_marker
             ? 0
             : EPROTO;
}

JNIEXPORT jint JNICALL Java_dev_glibcworker_snappy_Payload_checkpoint(
    JNIEnv *env, jclass type, jint n) {
  (void)type;
  int rc = identities(env);
  if (rc || n != steps) {
    return rc ? rc : EINVAL;
  }
  steps++;
  return 0;
}

JNIEXPORT jint JNICALL
Java_dev_glibcworker_snappy_Runner_finishCarrier(JNIEnv *env, jclass type) {
  (void)type;
  int rc = identities(env);
  if (!rc) {
    rc = p.leave(p.token, p.ticket);
  }
  if (!rc) {
    rc = p.finish(p.token, p.ticket);
  }
  return rc ? snappy_quarantine(rc) : snappy_leave_scope();
}

JNIEXPORT jint JNICALL Java_dev_glibcworker_snappy_Runner_reap(JNIEnv *env,
                                                               jclass type,
                                                               jclass codec) {
  (void)type;
  if (steps != 4 || gettid() == p.tid ||
      (*env)->UnregisterNatives(env, codec) != JNI_OK) {
    return snappy_quarantine(EPROTO);
  }
  return snappy_close();
}

JNIEXPORT jboolean JNICALL
Java_dev_glibcworker_snappy_Runner_resident(JNIEnv *env, jclass type) {
  (void)env;
  (void)type;
  return p.resident ? JNI_TRUE : JNI_FALSE;
}
