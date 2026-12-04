#define _GNU_SOURCE
#include "managed-exceptions.h"
#include "../native-carrier/dispositions.h"
#include <android/log.h>
#include <dlfcn.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

/* Only used by the optional retained-VM control. Hold the HotSpot class
 * through ART's work and release it on the new HotSpot carrier. */
static jclass hotspot_class;

static int exception_pending(JNIEnv *env) {
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionDescribe(env);
    (*env)->ExceptionClear(env);
    return 1;
  }
  return 0;
}

int managed_exceptions(JNIEnv *env, JavaVM *expected_vm,
                       enum managed_stage stage) {
  static const char *const names[] = {
      NULL,       "art_before",         "hotspot_first",
      "art_live", "hotspot_reattached", "art_final"};
  static const int calls[] = {0, 1, 1, 2, 2, 3};
  JavaVM *vm = NULL;
  if (stage < ART_BEFORE || stage > ART_FINAL || (*env)->GetJavaVM(env, &vm) ||
      vm != expected_vm) {
    return 1;
  }
  jclass cls = stage == HOTSPOT_REATTACHED
                   ? hotspot_class
                   : (*env)->FindClass(env, "probe/ManagedExceptions");
  if (exception_pending(env) || !cls) {
    return 1;
  }
  if (stage == HOTSPOT_FIRST) {
    hotspot_class = (*env)->NewGlobalRef(env, cls);
    if (exception_pending(env) || !hotspot_class) {
      return 1;
    }
  }
  jmethodID run = (*env)->GetStaticMethodID(env, cls, "run", "(I)[I");
  if (exception_pending(env) || !run) {
    return 1;
  }

  struct action_snapshot before, after;
  int pid = getpid(), tid = gettid();
  int seed = (pid ^ tid ^ ((int)stage * 131)) & 0x7fff;
  if (snapshot(&before)) {
    return 1;
  }
  jintArray response = (*env)->CallStaticObjectMethod(env, cls, run, seed);
  if (snapshot(&after) || exception_pending(env) || !response ||
      (*env)->GetArrayLength(env, response) != 6) {
    return 1;
  }
  jint result[6];
  (*env)->GetIntArrayRegion(env, response, 0, 6, result);
  if (exception_pending(env)) {
    return 1;
  }
  if (stage == HOTSPOT_REATTACHED) {
    (*env)->DeleteGlobalRef(env, hotspot_class);
    hotspot_class = NULL;
  }
  int domain = (stage == HOTSPOT_FIRST || stage == HOTSPOT_REATTACHED) ? 2 : 1;
  __android_log_print(
      ANDROID_LOG_INFO, "GWDualVM",
      "MANAGED_EXCEPTION pid=%d tid=%d vm=%p stage=%s division=%d null=%d "
      "bounds=%d "
      "seed=%d continued=%d call=%d domain=%d disposition_delta=%016llx",
      pid, tid, vm, names[stage], result[0], result[1], result[2], seed,
      result[3], result[4], result[5],
      (unsigned long long)difference(&before, &after));
  return result[0] != 32 || result[1] != 32 || result[2] != 32 ||
         result[3] != 33 * seed + 512 || result[4] != calls[stage] ||
         result[5] != domain;
}

/* Report a mapping for the observed entry, including local functions without a
 * dynamic symbol. An address alone cannot identify the sigaction caller. */
static void mapped_changes(JavaVM *vm, const char *stage,
                           const struct action_snapshot *before,
                           const struct action_snapshot *after) {
  uint64_t delta = difference(before, after);
  for (int signum = 1; signum <= 64; signum++) {
    if (!(delta & (UINT64_C(1) << (signum - 1)))) {
      continue;
    }
    unsigned long entry = after->words[signum][0];
    Dl_info info = {0};
    int resolved = entry > 1 && dladdr((void *)entry, &info) &&
                   info.dli_fbase && info.dli_fname;
    unsigned long base = resolved ? (unsigned long)info.dli_fbase : 0;
    const char *image =
        resolved
            ? info.dli_fname
            : (entry == 0 ? "default" : (entry == 1 ? "ignore" : "unknown"));
    __android_log_print(
        ANDROID_LOG_INFO, "GWDualVM",
        "MAPPED_ACTION pid=%d tid=%d vm=%p stage=%s signal=%d old_entry=%lx "
        "new_entry=%lx resolved=%d base=%lx offset=%lx image=%s",
        getpid(), gettid(), vm, stage, signum, before->words[signum][0], entry,
        resolved, base, resolved ? entry - base : 0, image);
  }
}

static int prime_mapping(JNIEnv *env, JavaVM *vm, jclass fixture,
                         struct action_snapshot *before_fault) {
  jmethodID prime = (*env)->GetStaticMethodID(env, fixture, "prime", "()I");
  if (exception_pending(env) || !prime) {
    return 1;
  }
  struct action_snapshot cold;
  if (snapshot(&cold)) {
    return 1;
  }
  __android_log_print(ANDROID_LOG_INFO, "GWDualVM",
                      "MAPPED_PRIME_BEGIN pid=%d tid=%d vm=%p bus_entry=%lx",
                      getpid(), gettid(), vm, cold.words[SIGBUS][0]);
  jint value = (*env)->CallStaticIntMethod(env, fixture, prime);
  if (snapshot(before_fault) || exception_pending(env)) {
    return 1;
  }
  mapped_changes(vm, "prime", &cold, before_fault);
  __android_log_print(ANDROID_LOG_INFO, "GWDualVM",
                      "MAPPED_PRIME_RESULT pid=%d tid=%d vm=%p bus_entry=%lx "
                      "disposition_delta=%016llx value=%d",
                      getpid(), gettid(), vm, before_fault->words[SIGBUS][0],
                      (unsigned long long)difference(&cold, before_fault),
                      value);
  return value != 90;
}

int managed_mapped_file(JNIEnv *env, JavaVM *expected_vm, int prime) {
  static const char expected[] =
      "mapped-before=90 truncated=0 caught=java.lang.InternalError "
      "mapped-after=107";
  JavaVM *vm = NULL;
  if ((*env)->GetJavaVM(env, &vm) || vm != expected_vm) {
    return 1;
  }
  jclass fixture = (*env)->FindClass(env, "probe/MappedFileFault");
  if (exception_pending(env) || !fixture) {
    return 1;
  }
  jmethodID check =
      (*env)->GetStaticMethodID(env, fixture, "check", "()Ljava/lang/String;");
  if (exception_pending(env) || !check) {
    return 1;
  }

  struct action_snapshot before, after;
  if (prime ? prime_mapping(env, vm, fixture, &before) : snapshot(&before)) {
    return 1;
  }
  __android_log_print(ANDROID_LOG_INFO, "GWDualVM",
                      "MAPPED_BEGIN pid=%d tid=%d vm=%p bus_entry=%lx",
                      getpid(), gettid(), vm, before.words[SIGBUS][0]);
  jstring returned = (*env)->CallStaticObjectMethod(env, fixture, check);
  if (snapshot(&after) || exception_pending(env) || !returned) {
    return 1;
  }

  mapped_changes(vm, "fault", &before, &after);

  const char *result = (*env)->GetStringUTFChars(env, returned, NULL);
  if (exception_pending(env) || !result) {
    return 1;
  }
  int match = !strcmp(result, expected);
  __android_log_print(
      ANDROID_LOG_INFO, "GWDualVM",
      "MAPPED_RESULT pid=%d tid=%d vm=%p bus_entry=%lx "
      "disposition_delta=%016llx action_details=1 matched=%d %.200s",
      getpid(), gettid(), vm, after.words[SIGBUS][0],
      (unsigned long long)difference(&before, &after), match, result);
  (*env)->ReleaseStringUTFChars(env, returned, result);
  return !match;
}
