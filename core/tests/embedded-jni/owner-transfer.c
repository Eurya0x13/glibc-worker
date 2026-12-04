#define _GNU_SOURCE
#include "session.h"
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <link.h>
#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

enum { LE_INITIAL = 31, IE_WRITTEN = 73, LE_WRITTEN = 91 };

static _Thread_local volatile int local_cell
    __attribute__((tls_model("local-exec"))) = LE_INITIAL;
static void *ie_image;
static void *(*initial_cell)(void);
static uintptr_t native_tp;

struct tls_index {
  size_t module, offset;
};

extern void *__tls_get_addr(struct tls_index *);

int owner_setup(struct session *p) {
  sigset_t mask;
  /* The owner executes pure GNU machine code with its own TP. Leave
   * application async signal handlers on the ART/bionic threads. */
  if (sigfillset(&mask) || sigprocmask(SIG_SETMASK, &mask, NULL)) {
    return errno;
  }

  native_tp = (uintptr_t)__builtin_thread_pointer();
  ie_image = dlopen(p->ie_image, RTLD_NOW | RTLD_LOCAL);
  if (!ie_image) {
    return ENOEXEC;
  }
  initial_cell = dlsym(ie_image, "initial_exec_address");
  if (!initial_cell) {
    return ENOENT;
  }
  return 0;
}

int owner_verify_fixed_tls(struct session *p) {
  if ((uintptr_t)__builtin_thread_pointer() != native_tp ||
      native_tp == p->physical) {
    return EPROTO;
  }

  /* The IE accessor never refreshes the owner's DTV after dlopen. Resolve
   * the only TLS object's address through the GNU loader for comparison. */
  struct tls_index index = {0};
  if (dlinfo(ie_image, RTLD_DI_TLS_MODID, &index.module) || !index.module) {
    return ENOENT;
  }
  int *initial = initial_cell();
  if (!initial || initial != __tls_get_addr(&index) || initial == &local_cell ||
      *initial != 0 || local_cell != LE_INITIAL) {
    return EFAULT;
  }

  *initial = IE_WRITTEN;
  local_cell = LE_WRITTEN;
  p->ie_verified = *(int *)initial_cell() == IE_WRITTEN;
  p->le_verified = local_cell == LE_WRITTEN;
  return p->ie_verified && p->le_verified ? 0 : EPROTO;
}

/* A native buffer view and one callback, for the four pinned Snappy exports.
 * The surrounding GNU thread has no way to enter a real JVM JNI function. */
struct owner_env {
  JNIEnv jni;
  int exception, pins, releases, views, invalid;
};

static struct owner_env *context(JNIEnv *env) {
  return (struct owner_env *)env;
}

static void *JNICALL pin(JNIEnv *env, jarray array, jboolean *copied) {
  ++context(env)->pins;
  if (copied) {
    *copied = JNI_FALSE;
  }
  return array;
}

static void JNICALL release(JNIEnv *env, jarray array, void *data, jint mode) {
  struct owner_env *ctx = context(env);
  ++ctx->releases;
  ctx->invalid |= array != data || mode != 0;
}

static void *JNICALL address(JNIEnv *env, jobject object) {
  ++context(env)->views;
  return object;
}

static jclass JNICALL object_class(JNIEnv *env, jobject codec) {
  context(env)->invalid |= codec != (jobject)env;
  return (jclass)env;
}

static jmethodID JNICALL method(JNIEnv *env, jclass cls, const char *name,
                                const char *signature) {
  if (cls != (jclass)env || strcmp(name, "throw_error") ||
      strcmp(signature, "(I)V")) {
    context(env)->invalid = 1;
    return NULL;
  }
  return (jmethodID)env;
}

static void JNICALL call(JNIEnv *env, jobject codec, jmethodID target,
                         va_list arguments) {
  struct owner_env *ctx = context(env);
  int code = va_arg(arguments, int);
  if (codec != (jobject)env || target != (jmethodID)env || code != 5 ||
      ctx->exception) {
    ctx->invalid = 1;
  }
  ctx->exception = code;
}

static const struct JNINativeInterface_ methods = {
    .GetPrimitiveArrayCritical = pin,
    .ReleasePrimitiveArrayCritical = release,
    .GetDirectBufferAddress = address,
    .GetObjectClass = object_class,
    .GetMethodID = method,
    .CallVoidMethodV = call,
};

int owner_transfer(struct snappy_transfer *job) {
  typedef jint(JNICALL * run)(JNIEnv *, jobject, jobject, jint, jint, jobject,
                              jint);
  run fn = job->entry;
  struct owner_env ctx = {.jni = &methods};
  if (!fn || !job->input || !job->output ||
      (uintptr_t)__builtin_thread_pointer() != native_tp) {
    return EINVAL;
  }

#if defined(__aarch64__)
  uintptr_t saved, after;
  uintptr_t marker = 0x1234abcd;
  __asm__ volatile("mov %0, x18\n\tmov x18, %1"
                   : "=&r"(saved)
                   : "r"(marker)
                   : "memory");
#endif
  int count =
      fn(&ctx.jni, (jobject)&ctx, job->input, 0, job->length, job->output, 0);
#if defined(__aarch64__)
  __asm__ volatile("mov %0, x18\n\tmov x18, %1"
                   : "=&r"(after)
                   : "r"(saved)
                   : "memory");
  job->x18_changed = marker != after;
#endif

  job->tid = gettid();
  job->count = count;
  job->exception = ctx.exception;
  if (ctx.invalid || ctx.pins != (job->array ? 2 : 0) ||
      ctx.releases != ctx.pins || ctx.views != (job->array ? 0 : 2) ||
      (uintptr_t)__builtin_thread_pointer() != native_tp ||
      *(int *)initial_cell() != IE_WRITTEN || local_cell != LE_WRITTEN) {
    return EPROTO;
  }
  return 0;
}

/* The pinned address overloads do not access either JNI parameter. Their
 * codec implementation can use x18, so execute it on the native GNU owner. */
int owner_zstd_call(struct zstd_call *job) {
  if (!job->entry || !job->dst || !job->src || job->dst_size < 0 ||
      job->src_size < 0 || (uintptr_t)__builtin_thread_pointer() != native_tp) {
    return EINVAL;
  }

  if (job->compress) {
    jlong(JNICALL * fn)(JNIEnv *, jclass, jlong, jlong, jlong, jlong, jint,
                        jboolean) = job->entry;
    job->result = fn(NULL, NULL, job->dst, job->dst_size, job->src,
                     job->src_size, job->level, (jboolean)job->checksum);
  } else {
    jlong(JNICALL * fn)(JNIEnv *, jclass, jlong, jlong, jlong, jlong) =
        job->entry;
    job->result =
        fn(NULL, NULL, job->dst, job->dst_size, job->src, job->src_size);
  }
  job->tid = gettid();
  return (uintptr_t)__builtin_thread_pointer() == native_tp ? 0 : EPROTO;
}
