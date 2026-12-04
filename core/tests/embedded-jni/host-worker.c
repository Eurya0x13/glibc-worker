#define _GNU_SOURCE
#include "host-worker.h"
#include "dlopen_backend.h"
#include "guest.h"
#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { WAIT_ATTEMPTS = 5000 };

struct callback_job {
  JavaVM *vm;
  struct worker_sample *sample;
  int tid, result;
};

struct close_job {
  const struct gw_dlopen_api_v1 *api;
  uint64_t id;
  _Atomic int done;
  int tid, result;
};

static int await_phase(const struct worker_sample *sample, int phase) {
  for (int i = 0; i < WAIT_ATTEMPTS; ++i) {
    if (atomic_load(&sample->phase) == phase) {
      return 1;
    }
    usleep(1000);
  }
  return 0;
}

/* Attach only the bionic helper. The GNU child exchanges integers and
 * keeps its real GNU TP, without borrowing a JVM pointer. */
static int callback(JavaVM *vm, int value) {
  JNIEnv *jni = NULL;
  JavaVMAttachArgs args = {JNI_VERSION_1_6, "gw-worker-host", NULL};
  if ((*vm)->GetEnv(vm, (void **)&jni, JNI_VERSION_1_6) != JNI_EDETACHED ||
      (*vm)->AttachCurrentThread(vm, &jni, &args) != JNI_OK || !jni) {
    return 0;
  }

  jclass cls = (*jni)->FindClass(jni, "probe/snappy/Payload");
  jmethodID reply =
      cls ? (*jni)->GetStaticMethodID(jni, cls, "workerReply", "(I)I") : NULL;
  int result = reply ? (*jni)->CallStaticIntMethod(jni, cls, reply, value) : 0;
  if ((*jni)->ExceptionCheck(jni)) {
    (*jni)->ExceptionClear(jni);
    result = 0;
  }
  if (cls) {
    (*jni)->DeleteLocalRef(jni, cls);
  }

  if ((*vm)->DetachCurrentThread(vm) != JNI_OK ||
      (*vm)->GetEnv(vm, (void **)&jni, JNI_VERSION_1_6) != JNI_EDETACHED) {
    return 0;
  }
  return result;
}

static void *host_helper(void *opaque) {
  struct callback_job *job = opaque;
  job->tid = gettid();
  if (await_phase(job->sample, WORKER_CALL)) {
    job->result = callback(job->vm, job->sample->value);
    job->sample->reply = job->result;
    atomic_store(&job->sample->phase, WORKER_REPLY);
  }
  return NULL;
}

static void *close_from_host(void *opaque) {
  struct close_job *job = opaque;
  struct gw_loader_error error = {0};
  job->tid = gettid();
  job->result = job->api->close(NULL, job->id, &error);
  atomic_store(&job->done, 1);
  return NULL;
}

static int observe_close(const struct close_job *job, int pinned) {
  enum gw_module_state expected = pinned ? GW_MODULE_CLOSING : GW_MODULE_STALE;
  for (int i = 0; i < WAIT_ATTEMPTS; ++i) {
    int state = job->api->module_state(job->id);
    int done = atomic_load(&job->done);
    if (state == expected && done == !pinned) {
      return 1;
    }
    usleep(1000);
  }
  return 0;
}

static int guest_is_alive(const struct worker_sample *sample) {
  return sample->pid == getpid() && sample->tid != gettid() &&
         syscall(SYS_tgkill, sample->pid, sample->tid, 0) == 0;
}

static _Atomic int host_winch;

static void record_winch(int number) {
  if (number == SIGWINCH) {
    atomic_fetch_add_explicit(&host_winch, 1, memory_order_relaxed);
  }
}

static int send_winch(struct worker_sample *sample) {
  if (guest_worker_signal()) {
    return 0;
  }
  if (sample->async_signal &&
      (guest_worker_signal() || atomic_load(&sample->directed_signal))) {
    return 0;
  }
  atomic_store(&sample->resume, 1);

  if (sample->async_signal &&
      (!await_phase(sample, WORKER_ASYNC_READY) ||
       atomic_load(&sample->directed_signal) != 1 || guest_worker_signal())) {
    return 0;
  }
  int expected = sample->async_signal ? 2 : 1;
  for (int i = 0; i < WAIT_ATTEMPTS; ++i) {
    if (atomic_load(&sample->directed_signal) == expected) {
      return 1;
    }
    if (atomic_load(&sample->phase) == WORKER_DONE) {
      break;
    }
    usleep(1000);
  }
  return 0;
}

/* Reserve the Host test window only when it has its default action. The
 * Guest can consume or handle the same number without replacing this entry. */
static int signal_trial(struct worker_sample *sample) {
  struct sigaction saved, action = {.sa_handler = record_winch};
  sigset_t mask;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGWINCH, NULL, &saved) || saved.sa_handler != SIG_DFL ||
      pthread_sigmask(SIG_SETMASK, NULL, &mask) ||
      sigismember(&mask, SIGWINCH) || sigaction(SIGWINCH, &action, NULL)) {
    return 0;
  }

  int received = !pthread_kill(pthread_self(), SIGWINCH) &&
                 atomic_load(&host_winch) == 1 && send_winch(sample) &&
                 atomic_load(&host_winch) == 1;
  int expected = 1;
  if (sample->async_signal && received) {
    received = !pthread_kill(pthread_self(), SIGWINCH);
    expected = 2;
  }

  struct sigaction active;
  if (sigaction(SIGWINCH, NULL, &active) || active.sa_handler != record_winch ||
      sigaction(SIGWINCH, &saved, NULL)) {
    return 0;
  }
  return received && atomic_load(&host_winch) == expected;
}

int worker_lifecycle(JavaVM *vm, uint64_t id, struct worker_sample *sample,
                     int pinned, char *out, size_t capacity, int *closer_tid) {
  const struct gw_dlopen_api_v1 *api =
      gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof *api);
  if (!api || !await_phase(sample, WORKER_WAITING) || !guest_is_alive(sample)) {
    return EPROTO;
  }

  struct callback_job call = {.vm = vm, .sample = sample};
  struct close_job close = {.api = api, .id = id};
  pthread_t helper, closer;
  int rc = pthread_create(&helper, NULL, host_helper, &call);
  if (rc) {
    return rc;
  }
  rc = pthread_create(&closer, NULL, close_from_host, &close);
  int observed = !rc && observe_close(&close, pinned) && guest_is_alive(sample);
  if (observed && gw_dlopen_enter(id)) {
    gw_dlopen_leave(id);
    observed = 0;
  }
  int split_signal = observed && signal_trial(sample);
  if (!split_signal) {
    atomic_store(&sample->resume, sample->async_signal ? 2 : 1);
  }
  if (pthread_join(helper, NULL)) {
    abort();
  }

  int joined = guest_worker_join() == 0;
  struct sigaction notification;
  int restored = !sample->async_signal ||
                 (!sigaction(WORKER_NOTIFICATION, NULL, &notification) &&
                  notification.sa_handler == SIG_DFL);
  int exited =
      syscall(SYS_tgkill, sample->pid, sample->tid, 0) == -1 && errno == ESRCH;
  int completed = atomic_load(&sample->phase) == WORKER_DONE &&
                  !sample->error && atomic_load(&sample->destructor) == 1 &&
                  call.result == WORKER_RESULT && call.tid != sample->tid;
  if (!split_signal || !joined || !restored || !exited || !completed) {
    gw_dlopen_quarantine();
  }
  if (!rc && pthread_join(closer, NULL)) {
    abort();
  }

  if (rc || !split_signal || !joined || !restored || !exited || !completed ||
      close.result != GW_OK || close.tid == call.tid || !guest_is_closed() ||
      guest_worker_pin_count(pinned) || guest_stop()) {
    __android_log_print(
        ANDROID_LOG_ERROR, "GWEmbedded",
        "worker check observed=%d signals=%d host=%d guest=%d "
        "join=%d restored=%d exited=%d dtor=%d callback=%d close=%d error=%d",
        observed, split_signal, atomic_load(&host_winch),
        atomic_load(&sample->directed_signal), joined, restored, exited,
        atomic_load(&sample->destructor), call.result, close.result,
        joined ? sample->error : 0);
    return EPROTO;
  }
  *closer_tid = close.tid;
  const char *mode = sample->async_signal        ? "async"
                     : sample->exit_with_pthread ? "pthread-exit"
                     : pinned                    ? "pinned"
                                                 : "unpinned";
  int n = snprintf(out, capacity,
                   "mode=worker-%s worker_tid=%d callback_tid=%d reply=%d "
                   "before_callback=%s worker_joined=1 image_released=1 "
                   "pin_auto=%d key_dtor=1 guest_winch=%d host_winch=%d "
                   "async=%d",
                   mode, sample->tid, call.tid, call.result,
                   pinned ? "closing" : "stale", pinned,
                   atomic_load(&sample->directed_signal),
                   atomic_load(&host_winch), sample->async_signal);
  return n < 0 || (size_t)n >= capacity ? EOVERFLOW : 0;
}
