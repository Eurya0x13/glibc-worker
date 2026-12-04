#define _GNU_SOURCE
#include "recovery-cases.h"
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <sys/mman.h>
#include <setjmp.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

struct continuation {
  sigjmp_buf jump;
  ucontext_t context, source, parked, anchor;
  void *stack;
  size_t stack_size;
  pthread_t thread;
  int stages, returned_from_java;
  volatile sig_atomic_t restored;
  int kind;
};

static struct continuation *active;

static int restore_locally(int use_context) {
  if (use_context) {
    ucontext_t target;
    volatile sig_atomic_t restored = 0;
    if (getcontext(&target)) {
      return 0;
    }
    if (restored) {
      return 1;
    }

    restored = 1;
    setcontext(&target);
    return 0;
  }

  sigjmp_buf target;
  int value = sigsetjmp(target, 1);
  if (!value) {
    siglongjmp(target, 53);
  }
  return value == 53;
}

/* This stack holds only Guest native frames. The JNI activation remains on
 * its original stack until the inner method returns along the VM's path. */
static void detached(void) {
  struct continuation *target = active;
  volatile int witness = 173;
  int *tls = &errno;
  if (target->kind == RECOVERY_SUSPENDED) {
    target->stages = 1;
    if (swapcontext(&target->parked, &target->anchor) || witness != 173 ||
        tls != &errno || pthread_self() != target->thread) {
      target->stages = -1;
      return;
    }
  }

  ++witness;
  ++target->stages;
  if (swapcontext(&target->parked, &target->source) || witness != 174 ||
      tls != &errno || pthread_self() != target->thread) {
    target->stages = -2;
    return;
  }
  if (target->kind == RECOVERY_SUSPENDED && !target->returned_from_java) {
    target->stages = -3;
    return;
  }
  ++target->stages;
}

static int prepare_detached(struct continuation *target) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  target->stack_size = page * 20;
  target->stack = mmap(NULL, target->stack_size, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (target->stack == MAP_FAILED) {
    return -1;
  }

  char *base = (char *)target->stack + page;
  size_t usable = target->stack_size - 2 * page;
  if (mprotect(base, usable, PROT_READ | PROT_WRITE)) {
    munmap(target->stack, target->stack_size);
    return -1;
  }

  target->thread = pthread_self();
  target->context.uc_stack = (stack_t){.ss_sp = base, .ss_size = usable};
  target->context.uc_link =
      target->kind == RECOVERY_SUSPENDED ? &target->anchor : &target->source;
  makecontext(&target->context, detached, 0);
  return 0;
}

static int run_parked(struct continuation *target) {
  volatile unsigned cookie = 0x47554553;
  pthread_t owner = pthread_self();
  int start = target->kind == RECOVERY_SUSPENDED;
  ucontext_t *destination = start ? &target->parked : &target->context;
  if (swapcontext(&target->source, destination)) {
    return 100 + errno;
  }
  if (target->stages != start + 1 || cookie != 0x47554553 ||
      pthread_self() != owner) {
    return 201;
  }

  if (start) {
    /* This inner JNI entry and both Java frames return before the outer
     * Guest resumes the same parked function for the last time. */
    return 0;
  }

  ++cookie;
  if (swapcontext(&target->source, &target->parked)) {
    return 300 + errno;
  }
  if (target->stages != start + 2 || cookie != 0x47554554 ||
      pthread_self() != owner) {
    return 401;
  }
  return 0;
}

#define CALL_CASES(method, type, id, arguments, value)  \
  switch (form) {                                       \
    case 0:                                             \
      value(*env)->method(env, type, id, behavior);     \
      break;                                            \
    case 1:                                             \
      value via_##method(env, type, id, behavior);      \
      break;                                            \
    case 2:                                             \
      value(*env)->method##A(env, type, id, arguments); \
      break;                                            \
  }

static void via_CallStaticVoidMethod(JNIEnv *env, jclass type, jmethodID id,
                                     ...) {
  va_list args;
  va_start(args, id);
  (*env)->CallStaticVoidMethodV(env, type, id, args);
  va_end(args);
}

static void via_CallVoidMethod(JNIEnv *env, jobject object, jmethodID id, ...) {
  va_list args;
  va_start(args, id);
  (*env)->CallVoidMethodV(env, object, id, args);
  va_end(args);
}

#define V_CALL(result, method, receiver_type)                     \
  static result via_##method(JNIEnv *env, receiver_type receiver, \
                             jmethodID id, ...) {                 \
    va_list args;                                                 \
    va_start(args, id);                                           \
    result value = (*env)->method##V(env, receiver, id, args);    \
    va_end(args);                                                 \
    return value;                                                 \
  }

V_CALL(jboolean, CallStaticBooleanMethod, jclass)
V_CALL(jobject, CallObjectMethod, jobject)

static int call_java(JNIEnv *env, jclass type, jobject object, int variant,
                     jint behavior) {
  const int form = variant % RECOVERY_ARGUMENT_FORMS;
  jvalue arguments[] = {{.i = behavior}};
  jmethodID id;
  switch (variant / RECOVERY_ARGUMENT_FORMS) {
    case 0:
      id = (*env)->GetStaticMethodID(env, type, "enter", "(I)V");
      if (!id) {
        return -1;
      }
      CALL_CASES(CallStaticVoidMethod, type, id, arguments, )
      return 0;
    case 1: {
      id = (*env)->GetStaticMethodID(env, type, "enterBoolean", "(I)Z");
      if (!id) {
        return -1;
      }
      jboolean boolean = JNI_FALSE;
      CALL_CASES(CallStaticBooleanMethod, type, id, arguments, boolean =)
      return behavior == RECOVERY_NORMAL && boolean != JNI_TRUE ? -1 : 0;
    }
    case 2:
      id = (*env)->GetMethodID(env, type, "enterInstance", "(I)V");
      if (!id) {
        return -1;
      }
      CALL_CASES(CallVoidMethod, object, id, arguments, )
      return 0;
    case 3: {
      id = (*env)->GetMethodID(env, type, "enterObject",
                               "(I)Ljava/lang/Object;");
      if (!id) {
        return -1;
      }
      jobject result = NULL;
      CALL_CASES(CallObjectMethod, object, id, arguments, result =)
      if (behavior == RECOVERY_NORMAL &&
          (!result || !(*env)->IsSameObject(env, object, result))) {
        return -1;
      }
      return 0;
    }
  }
  return -1;
}

JNIEXPORT jint JNICALL Java_probe_snappy_RecoveryWindow_runNative(
    JNIEnv *env, jclass type, jint kind, jint behavior, jobject receiver) {
  struct continuation target = {.kind = kind & RECOVERY_KIND_MASK};
  if (target.kind == RECOVERY_JUMP) {
    int value = sigsetjmp(target.jump, 1);
    if (value) {
      active = NULL;
      return value;
    }
  } else {
    if (getcontext(&target.context)) {
      return -1;
    }
    if (target.restored) {
      active = NULL;
      return 71;
    }
  }
  if ((target.kind == RECOVERY_PARK || target.kind == RECOVERY_SUSPENDED) &&
      prepare_detached(&target)) {
    return -1;
  }

  active = &target;
  int result = 0;
  if (target.kind == RECOVERY_SUSPENDED &&
      (swapcontext(&target.anchor, &target.context) || target.stages != 1)) {
    result = EPROTO;
  }
  if (!result) {
    result =
        call_java(env, type, receiver, kind >> RECOVERY_KIND_BITS, behavior);
    if (!result && target.kind == RECOVERY_SUSPENDED) {
      target.returned_from_java = 1;
      if (target.stages != 2 || swapcontext(&target.anchor, &target.parked) ||
          target.stages != 3) {
        result = EPROTO;
      }
    }
  }
  active = NULL;

  if (target.stack) {
    munmap(target.stack, target.stack_size);
  }
  return result;
}

JNIEXPORT jint JNICALL Java_probe_snappy_RecoveryWindow_request(
    JNIEnv *env, jclass type, jobject monitor, jboolean transfer) {
  (void)type;
  if (!active || (!transfer && active->kind <= RECOVERY_CONTEXT &&
                  !restore_locally(active->kind == RECOVERY_CONTEXT))) {
    return EPROTO;
  }

  if ((*env)->PushLocalFrame(env, 4) != JNI_OK) {
    return ENOMEM;
  }
  int status = EPROTO;
  jbyteArray bytes = (*env)->NewByteArray(env, 4);
  if (bytes && (*env)->MonitorEnter(env, monitor) == JNI_OK) {
    jbyte *view = (*env)->GetByteArrayElements(env, bytes, NULL);
    if (view) {
      status = 0;
      view[0] = 42;
      if (active->kind == RECOVERY_PARK || active->kind == RECOVERY_SUSPENDED) {
        status = run_parked(active);
        if (view[0] != 42) {
          status = EPROTO;
        }
      } else if (active->kind == RECOVERY_OVERLAP) {
        if (swapcontext(&active->source, &active->context) != -1 ||
            errno != EXDEV) {
          status = 500 + errno;
        }
      } else if (transfer) {
        if (active->kind == RECOVERY_CONTEXT) {
          active->restored = 1;
          setcontext(&active->context);
        } else {
          siglongjmp(active->jump, 71);
        }
      }
      (*env)->ReleaseByteArrayElements(env, bytes, view, JNI_ABORT);
    }
    (*env)->MonitorExit(env, monitor);
  }
  (*env)->PopLocalFrame(env, NULL);
  return status;
}
