#define _GNU_SOURCE
#include "../probe.h"
#include <android/log.h>
#include <errno.h>
#include <jni.h>
#include <jvmti.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define JNI_METHOD(name) Java_dev_glibcworker_hosttp_ArtEvents_##name
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "GWHostTP", __VA_ARGS__)
extern struct probe *art_event_probe(void);
static struct probe *p;
static jvmtiEnv *ti;
static jmethodID carrier_method;
static struct sigaction previous;
static _Atomic int observed, unexpected, active_gc, starts, completed, gc_hits;
static _Atomic uint64_t gc_begin_progress, gc_end_progress;
static _Atomic uintptr_t pc_offset;
static _Atomic int gc_enabled, last_gc_epoch, advancing_pauses;
static _Atomic uintptr_t matched_gc_offset;
static int use_observer;
static _Atomic uint64_t hit_before, hit_after;

_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2,
               "signal diagnostics need lock-free ARM64 atomics");

static uint64_t progress(void) {
  return atomic_load(&p->window.progress);
}

static int send_observer(void) {
  return syscall(SYS_tgkill, getpid(), p->carrier[0].tid, SIGWINCH);
}

// This diagnostic signal is always attributed to the fixture, including when
// requested from a real ART GC callback. Its ucontext supplies the actual PC.
static void observe(int signo, siginfo_t *info, void *context) {
  int saved = errno;
  uintptr_t pc = ((ucontext_t *)context)->uc_mcontext.pc;
  if (signo != SIGWINCH ||
      (info->si_code != SI_TKILL && info->si_code != SI_QUEUE) ||
      info->si_pid != getpid() || gettid() != p->carrier[0].tid ||
      pc < p->window.begin || pc >= p->window.end ||
      physical_tp() != p->carrier[0].physical) {
    atomic_fetch_add(&unexpected, 1);
  } else {
    atomic_store(&pc_offset, pc - p->window.begin);
    int epoch = info->si_code == SI_QUEUE ? info->si_value.sival_int : 0;
    if (epoch && atomic_load(&active_gc) == epoch) {
      atomic_store(&matched_gc_offset, pc - p->window.begin);
      atomic_store(&last_gc_epoch, epoch);
      atomic_fetch_add(&gc_hits, 1);
    }
    atomic_fetch_add(&observed, 1);
  }
  errno = saved;
}

static void JNICALL gc_start(jvmtiEnv *env) {
  (void)env;
  if (!atomic_load(&gc_enabled) || !progress() ||
      atomic_load(&p->window.release)) {
    return;
  }

  atomic_store(&gc_begin_progress, progress());
  int epoch = atomic_fetch_add(&starts, 1) + 1;
  atomic_store(&active_gc, epoch);
  if (!use_observer) {
    return;
  }
  siginfo_t note = {.si_signo = SIGWINCH, .si_code = SI_QUEUE};
  note.si_pid = getpid();
  note.si_uid = getuid();
  note.si_value.sival_int = epoch;
  if (syscall(SYS_rt_tgsigqueueinfo, note.si_pid, p->carrier[0].tid, SIGWINCH,
              &note)) {
    atomic_fetch_add(&unexpected, 1);
  }
}

static void JNICALL gc_finish(jvmtiEnv *env) {
  (void)env;
  int epoch = atomic_exchange(&active_gc, 0);
  if (epoch) {
    uint64_t a = atomic_load(&gc_begin_progress), b = progress();
    atomic_store(&gc_end_progress, b);
    if (b > a) {
      atomic_fetch_add(&advancing_pauses, 1);
    }
    if ((!use_observer || epoch == atomic_load(&last_gc_epoch)) && b > a) {
      atomic_store(&hit_before, a);
      atomic_store(&hit_after, b);
    }
    atomic_fetch_add(&completed, 1);
  }
}

JNIEXPORT jint JNICALL JNI_METHOD(configure)(JNIEnv *env, jclass cls,
                                             jboolean gc, jboolean observer,
                                             jclass probe) {
  (void)cls;
  JavaVM *vm;
  if ((*env)->GetJavaVM(env, &vm) != JNI_OK ||
      (*vm)->GetEnv(vm, (void **)&ti, JVMTI_VERSION_1_2) != JNI_OK) {
    return -1;
  }
  carrier_method = (*env)->GetStaticMethodID(env, probe, "carrier", "(I)I");
  if (!carrier_method) {
    return -2;
  }
  p = art_event_probe();
  p->window.enabled = 1;
  use_observer = observer;

  jvmtiCapabilities caps = {.can_suspend = 1,
                            .can_generate_garbage_collection_events = 1};
  jvmtiError err = (*ti)->AddCapabilities(ti, &caps);
  if (err) {
    return err;
  }
  struct sigaction action = {.sa_sigaction = observe,
                             .sa_flags = SA_SIGINFO | SA_RESTART};
  sigemptyset(&action.sa_mask);
  if (observer &&
      (sigaction(SIGWINCH, NULL, &previous) || previous.sa_handler != SIG_DFL ||
       sigaction(SIGWINCH, &action, NULL))) {
    return -3;
  }

  if (gc) {
    jvmtiEventCallbacks callbacks = {.GarbageCollectionStart = gc_start,
                                     .GarbageCollectionFinish = gc_finish};
    err = (*ti)->SetEventCallbacks(ti, &callbacks, sizeof callbacks);
    if (!err) {
      err = (*ti)->SetEventNotificationMode(
          ti, JVMTI_ENABLE, JVMTI_EVENT_GARBAGE_COLLECTION_START, NULL);
    }
    if (!err) {
      err = (*ti)->SetEventNotificationMode(
          ti, JVMTI_ENABLE, JVMTI_EVENT_GARBAGE_COLLECTION_FINISH, NULL);
    }
  }
  return err;
}

JNIEXPORT jlong JNICALL JNI_METHOD(awaitWindow)(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  for (int i = 0; i < 5000; i++) {
    if (progress() && !atomic_load(&p->cancelled)) {
      LOG("art_window tid=%d bytes=%lu", p->carrier[0].tid,
          (unsigned long)(p->window.end - p->window.begin));
      return progress();
    }
    usleep(1000);
  }
  return 0;
}

JNIEXPORT jboolean JNICALL JNI_METHOD(samplePc)(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  if (!use_observer) {
    return JNI_TRUE;
  }
  int before = atomic_load(&observed);
  if (send_observer()) {
    return JNI_FALSE;
  }
  for (int i = 0; i < 2000; i++) {
    if (atomic_load(&observed) > before) {
      return JNI_TRUE;
    }
    if (atomic_load(&unexpected)) {
      break;
    }
    usleep(100);
  }
  return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL JNI_METHOD(gcWitnessed)(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  atomic_store(&gc_enabled, 1);
  return atomic_load(&completed) >= 2 && atomic_load(&hit_after) > 0;
}

JNIEXPORT jint JNICALL JNI_METHOD(suspendTarget)(JNIEnv *env, jclass cls,
                                                 jthread target) {
  (void)env;
  (void)cls;
  return (*ti)->SuspendThread(ti, target);
}

JNIEXPORT jint JNICALL JNI_METHOD(resumeTarget)(JNIEnv *env, jclass cls,
                                                jthread target) {
  (void)env;
  (void)cls;
  return (*ti)->ResumeThread(ti, target);
}

JNIEXPORT jboolean JNICALL JNI_METHOD(checkSuspended)(JNIEnv *env, jclass cls,
                                                      jthread target) {
  (void)env;
  (void)cls;
  jint state = 0, count = 0;
  jvmtiFrameInfo frame;
  jvmtiError err = (*ti)->GetThreadState(ti, target, &state);
  if (!err) {
    err = (*ti)->GetStackTrace(ti, target, 0, 1, &frame, &count);
  }
  uint64_t before = progress();
  usleep(30000);
  uint64_t after = progress();
  int suspended = (state & JVMTI_THREAD_STATE_SUSPENDED) != 0;
  int top = !err && count == 1 && frame.method == carrier_method;
  LOG("art_suspend err=%d state=%x suspended=%d carrier_top=%d "
      "progress=%llu/%llu",
      err, state, suspended, top, (unsigned long long)before,
      (unsigned long long)after);
  return suspended && (state & JVMTI_THREAD_STATE_IN_NATIVE) && top &&
         after > before;
}

// The Guest marked the instruction boundary immediately before
// CallStaticIntMethod. The controller still holds the JVMTI suspension when it
// reads the target task.
JNIEXPORT jboolean JNICALL JNI_METHOD(parkedAtJni)(JNIEnv *env, jclass cls,
                                                   jthread target) {
  (void)env;
  (void)cls;
  jint state = 0;
  if ((*ti)->GetThreadState(ti, target, &state) != JVMTI_ERROR_NONE ||
      !(state & JVMTI_THREAD_STATE_SUSPENDED)) {
    return JNI_FALSE;
  }

  char path[80], line[512];
  snprintf(path, sizeof path, "/proc/self/task/%d/stat", p->carrier[0].tid);
  FILE *file = fopen(path, "r");
  if (!file) {
    return JNI_FALSE;
  }
  char *end = fgets(line, sizeof line, file) ? strrchr(line, ')') : NULL;
  fclose(file);
  char task_state = end && end[1] == ' ' ? end[2] : '?';
  LOG("art_suspend callback_task_state=%c jvmti_state=%x", task_state, state);
  return task_state == 'S' && atomic_load(&p->window.callback_pending);
}

JNIEXPORT void JNICALL JNI_METHOD(releaseWindow)(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  atomic_store(&p->window.release, 1);
}

JNIEXPORT jboolean JNICALL JNI_METHOD(atCallback)(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return atomic_load(&p->window.callback_pending) != 0;
}

JNIEXPORT jboolean JNICALL JNI_METHOD(finishObservation)(JNIEnv *env,
                                                         jclass cls,
                                                         jboolean gc) {
  (void)env;
  (void)cls;
  atomic_store(&gc_enabled, 0);
  // For GC the allocating thread stops applying pressure before this call.
  jvmtiError err = (*ti)->DisposeEnvironment(ti);
  int hits = atomic_load(&observed), bad = atomic_load(&unexpected);
  uint64_t first = atomic_load(&gc_begin_progress),
           last = atomic_load(&gc_end_progress);
  LOG("art_observer tid=%d pc_hits=%d last_offset=%lu invalid=%d gc_start=%d "
      "gc_finish=%d gc_pc_hits=%d gc_progress=%llu/%llu",
      p->carrier[0].tid, hits, (unsigned long)atomic_load(&pc_offset), bad,
      atomic_load(&starts), atomic_load(&completed), atomic_load(&gc_hits),
      (unsigned long long)first, (unsigned long long)last);
  if (gc) {
    LOG("art_gc advancing_pauses=%d matched_pc_offset=%ld "
        "matched_epoch_progress=%llu/%llu",
        atomic_load(&advancing_pauses),
        use_observer ? (long)atomic_load(&matched_gc_offset) : -1L,
        (unsigned long long)atomic_load(&hit_before),
        (unsigned long long)atomic_load(&hit_after));
  }
  int restored = !use_observer || !sigaction(SIGWINCH, &previous, NULL);
  return !err && restored && (use_observer ? hits > 0 : hits == 0) && !bad &&
         (!gc || (atomic_load(&completed) > 0 && atomic_load(&hit_after) > 0));
}
