#define _GNU_SOURCE
#include "sdk.h"
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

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
  const char *arguments[] = {addr};
  const struct gw_borrowed_owner_config config = {
      .loader_path = ld,
      .library_path = aliases,
      .program_path = owner,
      .arguments = arguments,
      .argument_count = 1,
  };
  int rc = gw_borrowed_owner_start(&config, NULL);
  return rc ? rc : snappy_await(&p.ready);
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

  struct snappy_exports exports;
  rc = snappy_open(&p, &exports);
  if (rc) {
    return rc;
  }

  JNINativeMethod bindings[] = {
      {"rawUncompress", "(JJJ)J", exports.decode},
      {"uncompressedLength", "(JJ)J", exports.size},
      {"isValidCompressedBuffer", "(JJJ)Z", exports.valid}};
  if ((*env)->RegisterNatives(env, codec, bindings, 3) != JNI_OK) {
    return snappy_quarantine(EPROTO);
  }
  rc = p.carrier.enter(p.carrier.token, p.carrier.ticket);
  if (!rc) {
    host_self = pthread_self();
    host_marker = 413;
    calling_env = env;
    *p.carrier.errno_slot() = guest_marker;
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
  int *cell = p.carrier.errno_slot();
  uintptr_t self = p.carrier.self();
  __asm__ volatile("mov %0, x18" : "=r"(after));
  return before == after && self == (uintptr_t)p.carrier.token &&
                 (uintptr_t)cell == p.carrier.tp + p.carrier.errno_offset &&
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
    rc = p.carrier.leave(p.carrier.token, p.carrier.ticket);
  }
  if (!rc) {
    rc = p.carrier.finish(p.carrier.token, p.carrier.ticket);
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
