#define _GNU_SOURCE
#include "guest.h"
#include "platform-state.h"
#include "signals/host-carrier-fault.h"
#include "signals/host-carrier-signal.h"
#include "signals/carrier-signal-io.h"
#include "host-transfer.h"
#include "release-codecs.h"
#include "session.h"
#include "dlopen_backend.h"
#include "loader_backend_internal.h"
#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static struct session session;
static char installed_image[PATH_MAX];
static char unload_key[GW_LOADER_PATH];
static struct full_bridge counters;
static const struct gw_loader_api_v1 *api;
static pthread_mutex_t owner_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t pin_broker;
static _Atomic int pin_stop, acquired_pins, released_pins;
static JNIEnv *carrier_env;
static _Atomic uint64_t handle;
static _Atomic(void *) raw[SNAPPY_METHOD_COUNT];
static _Atomic int found, calls[SNAPPY_METHOD_COUNT], exceptions, tls_checks,
    finished;
static _Thread_local int call_depth;
static uint64_t signal_pin;
static int carrier_command(enum request op);
static _Atomic int owner_calls, owner_tid, owner_x18;
static jclass payload_class;
static jmethodID current_load_entry;
static int expected_entry;
static _Atomic int watcher_tid, observed_entry;
static uint64_t admitted_ticket, previous_ticket, previous_handle;
static int codec_closer_tid;

static int await_owner(_Atomic int *reply) {
  for (int i = 0; i < 8000; ++i) {
    int value = atomic_load(reply);
    if (value) {
      return value == 1 ? 0 : -value;
    }
    usleep(1000);
  }
  return ETIMEDOUT;
}

static int start_owner(const char *loader, const char *aliases,
                       const char *owner) {
  char address[32];
  snprintf(address, sizeof address, "%lx", (unsigned long)&session);
  const char *arguments[] = {address};
  const struct gw_borrowed_owner_config config = {
      .loader_path = loader,
      .library_path = aliases,
      .program_path = owner,
      .arguments = arguments,
      .argument_count = 1,
  };
  int rc = gw_borrowed_owner_start(&config, NULL);
  return rc ? rc : await_owner(&session.ready);
}

/* All owner commands hold owner_lock. A timeout leaves the command and
 * storage intact: the GNU owner may still be consuming the request. */
static int submit_owner_request(enum request op) {
  atomic_store(&session.complete, 0);
  atomic_store(&session.request, op);
  return await_owner(&session.complete);
}

static int command(enum request op, struct gw_loader_error *error) {
  int rc = submit_owner_request(op);
  if (!rc) {
    return GW_OK;
  }

  char message[96];
  snprintf(message, sizeof message, "GNU Snappy owner operation %d failed (%d)",
           op, rc);
  __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM", "%s %s", message,
                      session.owner_error);
  atomic_fetch_add(&counters.errors, 1);
  gw_dlopen_quarantine();
  return gw_loader_fail(error, GW_E_QUARANTINED, message);
}

/* The signed APK contains the reviewed DSO. In bundled mode it is only a
 * reference for byte comparison. The owner opens the JAR-extracted inode. */
static int same_bytes(FILE *original, FILE *extracted) {
  unsigned char a[8192], b[8192];
  for (;;) {
    size_t n = fread(a, 1, sizeof a, original);
    size_t m = fread(b, 1, sizeof b, extracted);
    if (n != m || memcmp(a, b, n) || ferror(original) || ferror(extracted)) {
      return 0;
    }
    if (n < sizeof a) {
      return feof(original) && feof(extracted);
    }
  }
}

static int extracted_image(const char *dir, const char *path,
                           const struct stat *installed) {
  struct stat file;
  if (lstat(path, &file) || !S_ISREG(file.st_mode) ||
      (file.st_dev == installed->st_dev && file.st_ino == installed->st_ino)) {
    return 0;
  }

  const char *name = strrchr(path, '/');
  if (!name || (size_t)(name - path) != strlen(dir) ||
      strncmp(path, dir, strlen(dir))) {
    return 0;
  }

  FILE *original = fopen(installed_image, "rb");
  FILE *extracted = fopen(path, "rb");
  int ok = original && extracted && same_bytes(original, extracted);
  if (original) {
    fclose(original);
  }
  if (extracted) {
    fclose(extracted);
  }
  if (ok) {
    __android_log_print(
        ANDROID_LOG_INFO, "GWSnappyVM",
        "EXTRACTED_IMAGE pid=%d tid=%d name=%s extracted_dev=%llu "
        "extracted_ino=%llu "
        "installed_dev=%llu installed_ino=%llu",
        getpid(), gettid(), name + 1, (unsigned long long)file.st_dev,
        (unsigned long long)file.st_ino, (unsigned long long)installed->st_dev,
        (unsigned long long)installed->st_ino);
  }
  return ok;
}

static int resolve(JNIEnv *env, const char *path, char image[GW_LOADER_PATH],
                   struct gw_loader_error *error, void *unused) {
  (void)env;
  (void)unused;
  char resolved[PATH_MAX];
  struct stat installed, requested;
  if (stat(installed_image, &installed) || !realpath(path, resolved) ||
      stat(resolved, &requested)) {
    return gw_loader_fail(error, GW_E_IMAGE,
                          "Cannot identify the requested Snappy DSO");
  }

  const char *dir = getenv("GW_SNAPPY_TMPDIR");
  if (dir ? !extracted_image(dir, resolved, &installed)
          : (installed.st_dev != requested.st_dev ||
             installed.st_ino != requested.st_ino)) {
    return gw_loader_fail(error, GW_E_IMAGE, "Unexpected GNU image");
  }
  const char *chosen = dir ? resolved : installed_image;
  if (snprintf(image, GW_LOADER_PATH, "%s", chosen) >= GW_LOADER_PATH ||
      snprintf(unload_key, sizeof unload_key, "%s", path) >=
          (int)sizeof unload_key) {
    return gw_loader_fail(error, GW_E_IMAGE,
                          "Snappy image path exceeds loader capacity");
  }
  return GW_OK;
}

int guest_watch_load(JNIEnv *env, jclass payload, const char *mode) {
  if (!env || !payload || !mode || atomic_load(&watcher_tid)) {
    return EINVAL;
  }
  if (!strcmp(mode, "absolute") || !strcmp(mode, "bundled")) {
    expected_entry = 1;
  } else if (!strcmp(mode, "logical")) {
    expected_entry = 2;
  } else if (!strcmp(mode, "zstd")) {
    session.codec = CODEC_ZSTD;
    expected_entry = 3;
  } else if (!strcmp(mode, "lz4")) {
    session.codec = CODEC_LZ4;
    expected_entry = 4;
  } else {
    return EINVAL;
  }
  jmethodID probe =
      (*env)->GetStaticMethodID(env, payload, "currentLoadEntry", "()I");
  if (!probe) {
    return EPROTO;
  }
  payload_class = payload;
  current_load_entry = probe;
  atomic_store(&watcher_tid, gettid());
  return 0;
}

/* Inspect the stack while the real SDK load is in progress, before taking
 * the GNU owner lock. Java may resolve its own classes during inspection. */
static int check_load_entry(JNIEnv *env) {
  if (!env || atomic_load(&watcher_tid) != gettid()) {
    return 0;
  }
  jint route =
      (*env)->CallStaticIntMethod(env, payload_class, current_load_entry);
  if ((*env)->ExceptionCheck(env)) {
    return 0;
  }
  __android_log_print(ANDROID_LOG_INFO, "GWSnappyVM",
                      "LOAD_ENTRY pid=%d tid=%d entry=%d expected=%d", getpid(),
                      gettid(), route, expected_entry);
  atomic_store(&observed_entry, route);
  return route == expected_entry;
}

static int verify_tls_models(void) {
  struct session *p = &session;
  int error = p->carrier.enter(p->carrier.token, p->carrier.ticket);
  if (error) {
    return error;
  }

  int host_errno = errno;
  for (size_t i = 0; i < TLS_MODELS; ++i) {
    int *cell = p->tls[i].address();
    int fixed =
        (uintptr_t)cell - (uintptr_t)p->carrier.storage < p->carrier.size;
    if (!cell || cell == p->tls[i].owner_address ||
        *cell != TLS_INITIAL_VALUE || fixed != (i == TLS_MODEL_STATIC_DESC)) {
      break;
    }
    *cell = TLS_CARRIER_VALUE;
    if (p->tls[i].address() != cell || *cell != TLS_CARRIER_VALUE ||
        *p->tls[i].owner_address != TLS_OWNER_VALUE || errno != host_errno ||
        (uintptr_t)__builtin_thread_pointer() != p->physical) {
      break;
    }
    ++p->dynamic_tls_verified;
  }

  error = p->carrier.leave(p->carrier.token, p->carrier.ticket);
  return error ? error : p->dynamic_tls_verified == TLS_MODELS ? 0 : EPROTO;
}

static jint load(JNIEnv *env, uint64_t id, const char *path,
                 struct gw_loader_error *error) {
  if (!session.worker_mode && !check_load_entry(env)) {
    atomic_fetch_add(&counters.errors, 1);
    gw_loader_fail(error, GW_E_BRIDGE, "Missing expected Snappy load stack");
    return JNI_ERR;
  }

  pthread_mutex_lock(&owner_lock);
  jint version = JNI_ERR;
  if (atomic_load(&handle) ||
      snprintf(session.module, sizeof session.module, "%s", path) >=
          (int)sizeof session.module) {
    gw_loader_fail(error, GW_E_IMAGE, "Invalid Snappy load");
  } else {
    session.tid = gettid();
    session.physical = (uintptr_t)__builtin_thread_pointer();
    if (command(OPEN, error) == GW_OK &&
        (session.codec || command(CHECK_FIXED_TLS, error) == GW_OK)) {
      int tls = session.codec ? 0 : verify_tls_models();
      if (tls) {
        __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM",
                            "Guest TLS model %d failed: %d",
                            session.dynamic_tls_verified, tls);
        gw_dlopen_quarantine();
        gw_loader_fail(error, GW_E_QUARANTINED, "Guest TLS model probe failed");
      } else {
        carrier_env = env;
        admitted_ticket = session.carrier.ticket;
        atomic_store(&handle, id);
        atomic_fetch_add(&counters.loads, 1);
        /* The release DSO's dynamic symbol inventory has no JNI_OnLoad. */
        version = JNI_VERSION_1_1;
      }
    }
  }
  pthread_mutex_unlock(&owner_lock);
  return version;
}

static int same_carrier(JNIEnv *env) {
  return gettid() == session.tid &&
         (uintptr_t)__builtin_thread_pointer() == session.physical &&
         env == carrier_env;
}

static int logical_tls(void) {
  int *cell = session.carrier.errno_slot();
  return session.carrier.self() == (uintptr_t)session.carrier.token &&
         cell != &errno &&
         (uintptr_t)cell == session.carrier.tp + session.carrier.errno_offset &&
         (uintptr_t)__builtin_thread_pointer() == session.physical;
}

static void fail_call(JNIEnv *env) {
  atomic_fetch_add(&counters.errors, 1);
  gw_dlopen_quarantine();
  if (!(*env)->ExceptionCheck(env)) {
    jclass error = (*env)->FindClass(env, "java/lang/IllegalStateException");
    if (error) {
      (*env)->ThrowNew(env, error, "Invalid logical GNU carrier or scope");
      (*env)->DeleteLocalRef(env, error);
    }
  }
}

void *guest_native_enter(JNIEnv *env, unsigned method) {
  uint64_t id = atomic_load(&handle);
  void *entry = atomic_load(&raw[method]);
  if (!entry || !same_carrier(env) || atomic_load(&finished) ||
      !gw_loader_scope_enter(id)) {
    fail_call(env);
    return NULL;
  }
  int rc = session.carrier.enter(session.carrier.token, session.carrier.ticket);
  if (rc || !logical_tls()) {
    if (!rc) {
      session.carrier.leave(session.carrier.token, session.carrier.ticket);
    }
    gw_loader_scope_leave(id);
    fail_call(env);
    return NULL;
  }

  ++call_depth;
  atomic_fetch_add(&tls_checks, 1);
  atomic_fetch_add(&calls[method], 1);
  return entry;
}

/* Preserve the original Snappy Java exception across both scope exits. */
void guest_native_leave(JNIEnv *env) {
  int valid = logical_tls();
  int left =
      session.carrier.leave(session.carrier.token, session.carrier.ticket) == 0;
  --call_depth;
  int released = gw_loader_scope_leave(atomic_load(&handle));
  if (!valid || !left || !released || !same_carrier(env)) {
    fail_call(env);
    return;
  }
  atomic_fetch_add(&tls_checks, 1);
  if ((*env)->ExceptionCheck(env)) {
    atomic_fetch_add(&exceptions, 1);
  }
}

static jlong JNICALL decode(JNIEnv *env, jobject codec, jlong src, jlong bytes,
                            jlong dst) {
  jlong(JNICALL * fn)(JNIEnv *, jobject, jlong, jlong, jlong) =
      guest_native_enter(env, SNAPPY_ADDRESS_DECODE);
  if (!fn) {
    return 0;
  }
  jlong result = fn(env, codec, src, bytes, dst);
  guest_native_leave(env);
  return result;
}

static jlong JNICALL size(JNIEnv *env, jobject codec, jlong src, jlong bytes) {
  jlong(JNICALL * fn)(JNIEnv *, jobject, jlong, jlong) =
      guest_native_enter(env, SNAPPY_ADDRESS_SIZE);
  if (!fn) {
    return 0;
  }
  jlong result = fn(env, codec, src, bytes);
  guest_native_leave(env);
  return result;
}

static jboolean JNICALL valid(JNIEnv *env, jobject codec, jlong src,
                              jlong offset, jlong bytes) {
  jboolean(JNICALL * fn)(JNIEnv *, jobject, jlong, jlong, jlong) =
      guest_native_enter(env, SNAPPY_ADDRESS_VALID);
  if (!fn) {
    return JNI_FALSE;
  }
  jboolean result = fn(env, codec, src, offset, bytes);
  guest_native_leave(env);
  return result;
}

static int submit(struct snappy_transfer *job) {
  pthread_mutex_lock(&owner_lock);
  session.transfer = *job;
  struct gw_loader_error error = {0};

  /* Check only the transfer. The surrounding JNI staging and exception
   * delivery may execute Java code on this thread. */
  uintptr_t platform = platform_state();
  int ok = command(TRANSFER, &error) == GW_OK;
  if (ok) {
    *job = session.transfer;
    if (platform_state() != platform || job->tid == session.tid ||
        (atomic_load(&owner_tid) && atomic_load(&owner_tid) != job->tid)) {
      __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM",
                          "GNU transfer changed Host register or owner TID");
      gw_dlopen_quarantine();
      atomic_fetch_add(&counters.errors, 1);
      ok = 0;
    } else {
      atomic_store(&owner_tid, job->tid);
      atomic_fetch_add(&owner_x18, job->x18_changed);
      atomic_fetch_add(&owner_calls, 1);
    }
  }
  pthread_mutex_unlock(&owner_lock);
  return ok;
}

static jint transfer(enum snappy_method method, JNIEnv *env, jobject codec,
                     jobject src, jint offset, jint bytes, jobject dst,
                     jint position) {
  void *entry = guest_native_enter(env, method);
  if (!entry) {
    return 0;
  }

  int array = method == SNAPPY_ARRAY_COMPRESS || method == SNAPPY_ARRAY_DECODE;
  int compress =
      method == SNAPPY_ARRAY_COMPRESS || method == SNAPPY_BUFFER_COMPRESS;
  jint result = host_transfer(env, codec, src, offset, bytes, dst, position,
                              array, compress, entry, submit);
  guest_native_leave(env);
  return result;
}

static jint source_size(enum snappy_method method, JNIEnv *env, jobject codec,
                        jobject src, jint offset, jint bytes) {
  jint(JNICALL * fn)(JNIEnv *, jobject, jobject, jint, jint) =
      guest_native_enter(env, method);
  if (!fn) {
    return 0;
  }
  jint result = fn(env, codec, src, offset, bytes);
  guest_native_leave(env);
  return result;
}

static jboolean source_valid(enum snappy_method method, JNIEnv *env,
                             jobject codec, jobject src, jint offset,
                             jint bytes) {
  jboolean(JNICALL * fn)(JNIEnv *, jobject, jobject, jint, jint) =
      guest_native_enter(env, method);
  if (!fn) {
    return JNI_FALSE;
  }
  jboolean result = fn(env, codec, src, offset, bytes);
  guest_native_leave(env);
  return result;
}

static jint JNICALL array_compress(JNIEnv *env, jobject codec, jobject src,
                                   jint offset, jint bytes, jobject dst,
                                   jint position) {
  return transfer(SNAPPY_ARRAY_COMPRESS, env, codec, src, offset, bytes, dst,
                  position);
}

static jint JNICALL array_decode(JNIEnv *env, jobject codec, jobject src,
                                 jint offset, jint bytes, jobject dst,
                                 jint position) {
  return transfer(SNAPPY_ARRAY_DECODE, env, codec, src, offset, bytes, dst,
                  position);
}

static jint JNICALL array_size(JNIEnv *env, jobject codec, jobject src,
                               jint offset, jint bytes) {
  return source_size(SNAPPY_ARRAY_SIZE, env, codec, src, offset, bytes);
}

static jboolean JNICALL array_valid(JNIEnv *env, jobject codec, jobject src,
                                    jint offset, jint bytes) {
  return source_valid(SNAPPY_ARRAY_VALID, env, codec, src, offset, bytes);
}

static jint JNICALL buffer_compress(JNIEnv *env, jobject codec, jobject src,
                                    jint offset, jint bytes, jobject dst,
                                    jint position) {
  return transfer(SNAPPY_BUFFER_COMPRESS, env, codec, src, offset, bytes, dst,
                  position);
}

static jint JNICALL buffer_decode(JNIEnv *env, jobject codec, jobject src,
                                  jint offset, jint bytes, jobject dst,
                                  jint position) {
  return transfer(SNAPPY_BUFFER_DECODE, env, codec, src, offset, bytes, dst,
                  position);
}

static jint JNICALL buffer_size(JNIEnv *env, jobject codec, jobject src,
                                jint offset, jint bytes) {
  return source_size(SNAPPY_BUFFER_SIZE, env, codec, src, offset, bytes);
}

static jboolean JNICALL buffer_valid(JNIEnv *env, jobject codec, jobject src,
                                     jint offset, jint bytes) {
  return source_valid(SNAPPY_BUFFER_VALID, env, codec, src, offset, bytes);
}

static jint JNICALL max_length(JNIEnv *env, jobject codec, jint bytes) {
  jint(JNICALL * fn)(JNIEnv *, jobject, jint) =
      guest_native_enter(env, SNAPPY_MAX_LENGTH);
  if (!fn) {
    return 0;
  }
  jint result = fn(env, codec, bytes);
  guest_native_leave(env);
  return result;
}

#define SNAPPY_JNI "Java_org_xerial_snappy_SnappyNative_"
#define OBJECT_JNI "Ljava_lang_Object_2"
#define BUFFER_JNI "Ljava_nio_ByteBuffer_2"
#define OBJECT_SIG "Ljava/lang/Object;"
#define BUFFER_SIG "Ljava/nio/ByteBuffer;"

static const struct native_binding methods[SNAPPY_METHOD_COUNT] = {
    [SNAPPY_ADDRESS_DECODE] = {SNAPPY_JNI "rawUncompress__JJJ", "(JJJ)J",
                               decode},
    [SNAPPY_ADDRESS_SIZE] = {SNAPPY_JNI "uncompressedLength__JJ", "(JJ)J",
                             size},
    [SNAPPY_ADDRESS_VALID] = {SNAPPY_JNI "isValidCompressedBuffer__JJJ",
                              "(JJJ)Z", valid},
    [SNAPPY_ARRAY_COMPRESS] = {SNAPPY_JNI "rawCompress__" OBJECT_JNI
                                          "II" OBJECT_JNI "I",
                               "(" OBJECT_SIG "II" OBJECT_SIG "I)I",
                               array_compress},
    [SNAPPY_ARRAY_DECODE] = {SNAPPY_JNI "rawUncompress__" OBJECT_JNI
                                        "II" OBJECT_JNI "I",
                             "(" OBJECT_SIG "II" OBJECT_SIG "I)I",
                             array_decode},
    [SNAPPY_ARRAY_SIZE] = {SNAPPY_JNI "uncompressedLength__" OBJECT_JNI "II",
                           "(" OBJECT_SIG "II)I", array_size},
    [SNAPPY_ARRAY_VALID] = {SNAPPY_JNI "isValidCompressedBuffer__" OBJECT_JNI
                                       "II",
                            "(" OBJECT_SIG "II)Z", array_valid},
    [SNAPPY_BUFFER_COMPRESS] = {SNAPPY_JNI "rawCompress__" BUFFER_JNI
                                           "II" BUFFER_JNI "I",
                                "(" BUFFER_SIG "II" BUFFER_SIG "I)I",
                                buffer_compress},
    [SNAPPY_BUFFER_DECODE] = {SNAPPY_JNI "rawUncompress__" BUFFER_JNI
                                         "II" BUFFER_JNI "I",
                              "(" BUFFER_SIG "II" BUFFER_SIG "I)I",
                              buffer_decode},
    [SNAPPY_BUFFER_SIZE] = {SNAPPY_JNI "uncompressedLength__" BUFFER_JNI "II",
                            "(" BUFFER_SIG "II)I", buffer_size},
    [SNAPPY_BUFFER_VALID] = {SNAPPY_JNI "isValidCompressedBuffer__" BUFFER_JNI
                                        "II",
                             "(" BUFFER_SIG "II)Z", buffer_valid},
    [SNAPPY_MAX_LENGTH] = {SNAPPY_JNI "maxCompressedLength", "(I)I",
                           max_length},
};

static int find(JNIEnv *env, uint64_t id, const char *symbol,
                const char *signature, void **entry,
                struct gw_loader_error *error) {
  (void)env;
  if (id != atomic_load(&handle)) {
    return gw_loader_fail(error, GW_E_HANDLE, "Unexpected Snappy handle");
  }
  *entry = NULL;
  size_t count = SNAPPY_METHOD_COUNT;
  const struct native_binding *bindings =
      session.codec ? codec_bindings(session.codec, &count) : methods;
  for (size_t i = 0; i < count; ++i) {
    if (strcmp(symbol, bindings[i].symbol) ||
        strcmp(signature, bindings[i].signature)) {
      continue;
    }

    pthread_mutex_lock(&owner_lock);
    int n = snprintf(session.symbol, sizeof session.symbol, "%s", symbol);
    if (n < 0 || (size_t)n >= sizeof session.symbol) {
      pthread_mutex_unlock(&owner_lock);
      return gw_loader_fail(error, GW_E_ARGUMENT, "Snappy symbol too long");
    }
    int rc = command(FIND, error);
    if (rc == GW_OK && session.entry) {
      atomic_store(&raw[i], session.entry);
      atomic_fetch_or(&found, 1 << i);
      *entry = bindings[i].guard;
    }
    pthread_mutex_unlock(&owner_lock);
    return rc == GW_OK && !*entry ? GW_NOT_FOUND : rc;
  }
  return GW_NOT_FOUND;
}

int guest_finish_carrier(JNIEnv *env) {
  if (!atomic_load(&handle) || !same_carrier(env) || call_depth ||
      atomic_load(&finished) || (*env)->ExceptionCheck(env)) {
    return EBUSY;
  }
  if (signal_pin) {
    int closed =
        host_carrier_broker_close(&session.carrier_signal, carrier_command);
    if (closed) {
      gw_dlopen_quarantine();
      return closed;
    }
  }

  int rc;
  if (session.carrier.detach) {
    rc = gw_borrowed_carrier_retire(&session.carrier);
    if (!rc && session.carrier.enter(session.carrier.token,
                                     session.carrier.ticket) != ESRCH) {
      rc = EOWNERDEAD;
    }
  } else {
    rc = session.carrier.finish(session.carrier.token, session.carrier.ticket);
  }
  if (!rc) {
    atomic_store(&finished, 1);
    if (signal_pin) {
      /* The closer may proceed the instant the last pin is released. */
      gw_dlopen_leave(signal_pin);
      signal_pin = 0;
    }
  } else if (signal_pin || rc == EOWNERDEAD) {
    gw_dlopen_quarantine();
    return EOWNERDEAD;
  }
  return rc;
}

static void *service_pins(void *unused) {
  (void)unused;
  while (!atomic_load(&pin_stop)) {
    struct worker_pin_request *request =
        atomic_exchange(&session.worker_pin, NULL);
    if (!request) {
      usleep(1000);
      continue;
    }

    int reply = -EINVAL;
    if (request->module == session.worker_module) {
      if (!request->release && gw_dlopen_enter(request->module)) {
        atomic_fetch_add(&acquired_pins, 1);
        reply = 1;
      } else if (!request->release) {
        reply = -EBUSY;
      } else if (atomic_load(&acquired_pins) > atomic_load(&released_pins)) {
        gw_dlopen_leave(request->module);
        atomic_fetch_add(&released_pins, 1);
        reply = 1;
      }
    }
    if (request->release && reply != 1) {
      gw_dlopen_quarantine();
    }
    atomic_store(&request->reply, reply);
  }
  return NULL;
}

int guest_worker_start(JNIEnv *env, int pinned, int pthread_exit_path,
                       int async, struct worker_sample **sample, uint64_t *id) {
  session.worker_mode = 1;
  session.worker.keep_image = !pinned;
  session.worker.exit_with_pthread = pthread_exit_path;
  session.worker.async_signal = async;
  struct gw_loader_error error = {0};
  struct gw_loader_library image;
  if (api->open(env, installed_image, GW_OPEN_AUTO, &image, &error) != GW_OK ||
      !gw_dlopen_scope_enter(image.handle)) {
    return EPROTO;
  }

  session.worker_module = image.handle;
  int rc = pinned ? pthread_create(&pin_broker, NULL, service_pins, NULL) : 0;
  if (!rc) {
    pthread_mutex_lock(&owner_lock);
    rc = command(WORKER_START, &error) == GW_OK ? 0 : EPROTO;
    pthread_mutex_unlock(&owner_lock);
  }
  if (!gw_dlopen_scope_leave(image.handle) || rc) {
    return EPROTO;
  }

  *sample = &session.worker;
  *id = image.handle;
  return guest_finish_carrier(env);
}

static int owner_command(enum request op) {
  struct gw_loader_error error = {0};
  pthread_mutex_lock(&owner_lock);
  int rc = command(op, &error);
  pthread_mutex_unlock(&owner_lock);
  return rc == GW_OK ? 0 : EPROTO;
}

int guest_worker_signal(void) {
  return owner_command(WORKER_SIGNAL);
}

int guest_worker_join(void) {
  return owner_command(WORKER_JOIN);
}

static int carrier_command(enum request op) {
  pthread_mutex_lock(&owner_lock);
  int error = submit_owner_request(op);
  pthread_mutex_unlock(&owner_lock);

  if (error == ETIMEDOUT) {
    /* The owner may still publish a notification. Keep the carrier masked
     * and its lease and module pin alive until the test process exits. */
    gw_dlopen_quarantine();
    return EOWNERDEAD;
  }
  return error;
}

static int carrier_errno(int seed, int expected) {
  int error =
      session.carrier.enter(session.carrier.token, session.carrier.ticket);
  if (error) {
    return error;
  }
  int *cell = session.carrier.errno_slot();
  int valid = logical_tls() && (seed || *cell == expected);
  if (seed && valid) {
    *cell = EDOM;
  }

  error = session.carrier.leave(session.carrier.token, session.carrier.ticket);
  return error ? error : valid ? 0 : EPROTO;
}

int guest_carrier_signals_attach(JNIEnv *env) {
  if (!session.carrier.detach) {
    return ENOTSUP;
  }
  uint64_t id = atomic_load(&handle);
  if (!same_carrier(env) || signal_pin || call_depth ||
      atomic_load(&finished) || !gw_dlopen_enter(id)) {
    return EBUSY;
  }

  if (session.carrier.detach(session.carrier.token, session.carrier.ticket) !=
      EBUSY) {
    gw_dlopen_quarantine();
    return EOWNERDEAD;
  }

  session.carrier_signal.compatibility = 1;
  int error =
      host_carrier_broker_open(&session.carrier_signal, carrier_command);
  if (error == EOWNERDEAD) {
    gw_dlopen_quarantine();
  } else if (error) {
    gw_dlopen_leave(id);
  } else {
    signal_pin = id;
  }
  return error;
}

int guest_carrier_signals_probe(JNIEnv *env) {
  if (!same_carrier(env)) {
    return EBUSY;
  }

  uint64_t id = signal_pin;
  if (!id || call_depth || !gw_dlopen_scope_enter(id)) {
    return EBUSY;
  }

  int error = carrier_errno(1, ERANGE);
  if (!error) {
    struct carrier_signal_sample *sample = &session.carrier_signal;
    atomic_store(&sample->delivered, 0);
    atomic_store(&sample->native_jumps, 0);
    atomic_store(&sample->rejected_contexts, 0);
    error = host_carrier_compatibility_cases(sample, carrier_command);
    if (!error) {
      error = host_carrier_io(sample, carrier_command);
    }
  }
  if (!error) {
    error = carrier_errno(0, ERANGE);
  }
  if (error != EOWNERDEAD && !gw_dlopen_scope_leave(id) && !error) {
    error = EPROTO;
  }
  return error;
}

int guest_carrier_close_probe(JNIEnv *env) {
  if (!same_carrier(env) || !signal_pin || call_depth) {
    return EBUSY;
  }
  int error = carrier_errno(1, ERANGE);
  return error ? error
               : host_carrier_close_probe(&session.carrier_signal,
                                          carrier_command);
}

/* Called by a Host thread. Acknowledge the held handler only after a real
 * HotSpot library unload is waiting on the carrier's module pin. */
int guest_carrier_close_state(void) {
  _Atomic int *gate = &session.carrier_signal.close_gate;
  int held = 2;
  if (atomic_load(gate) == held &&
      api->module_state(atomic_load(&handle)) == GW_MODULE_CLOSING) {
    atomic_compare_exchange_strong(gate, &held, 3);
  }
  return atomic_load(gate);
}

static int carrier_delivery(JNIEnv *env, struct java_signal_evidence *evidence,
                            struct host_wait_report *report, int compatibility,
                            int recovery) {
  uint64_t id = atomic_load(&handle);
  if (!same_carrier(env) || signal_pin || !gw_dlopen_scope_enter(id)) {
    return EBUSY;
  }

  int expected_errno = ERANGE;
  int error = carrier_errno(1, expected_errno);
  if (!error && compatibility) {
    error = host_carrier_compatibility(&session, carrier_command,
                                       recovery ? env : NULL, &expected_errno);
  } else if (!error) {
    error = report ? host_carrier_wait(&session.carrier_signal, carrier_command,
                                       env, report)
                   : host_carrier_signal(&session.carrier_signal,
                                         carrier_command, env, evidence);
  }
  if (!error) {
    error = carrier_errno(0, expected_errno);
  }
  if (error != EOWNERDEAD && !gw_dlopen_scope_leave(id) && !error) {
    error = EPROTO;
  }

  if (error) {
    __android_log_print(
        ANDROID_LOG_ERROR, "GWSnappyVM",
        "carrier signal phase=%d pc=%lx range=%lx-%lx tid=%d error=%d",
        atomic_load(&session.carrier_signal.phase),
        (unsigned long)session.carrier_signal.pc,
        (unsigned long)session.carrier_signal.begin,
        (unsigned long)session.carrier_signal.end, session.carrier_signal.tid,
        error);
  }
  return error;
}

int guest_carrier_signal(JNIEnv *env, uintptr_t *pc,
                         struct java_signal_evidence *evidence) {
  int error = carrier_delivery(env, evidence, NULL, 0, 0);
  *pc = session.carrier_signal.pc;
  return error;
}

int guest_carrier_wait(JNIEnv *env, struct host_wait_report *report) {
  return carrier_delivery(env, NULL, report, 0, 0);
}

int guest_carrier_compatibility(JNIEnv *env) {
  return carrier_delivery(env, NULL, NULL, 1, 0);
}

int guest_carrier_recovery(JNIEnv *env) {
  return carrier_delivery(env, NULL, NULL, 1, 1);
}

int guest_carrier_fault(JNIEnv *env, int number, uintptr_t *pc, int *injected) {
  uint64_t id = atomic_load(&handle);
  if (!same_carrier(env) || signal_pin || !gw_dlopen_scope_enter(id)) {
    return EBUSY;
  }

  int error = host_carrier_fault(&session, env, number, carrier_command);
  if (error == EOWNERDEAD) {
    gw_dlopen_quarantine();
  }
  if (error != EOWNERDEAD && !gw_dlopen_scope_leave(id) && !error) {
    error = EPROTO;
  }
  *pc = session.carrier_fault.pc;
  *injected = session.carrier_fault.injected;
  return error;
}

int guest_worker_pin_count(int expected) {
  if (expected) {
    atomic_store(&pin_stop, 1);
    if (pthread_join(pin_broker, NULL)) {
      return EPROTO;
    }
  }
  return atomic_load(&acquired_pins) == expected &&
                 atomic_load(&released_pins) == expected
             ? 0
             : EPROTO;
}

static int close_module(JNIEnv *env, uint64_t id,
                        struct gw_loader_error *error) {
  (void)env;
  if (id != atomic_load(&handle) || !atomic_load(&finished) ||
      gettid() == session.tid) {
    return gw_loader_fail(error, GW_E_BUSY, "Snappy carrier is not retired");
  }
  pthread_mutex_lock(&owner_lock);
  int rc = command(CLOSE, error);
  if (rc == GW_OK && session.codec) {
    codec_closer_tid = gettid();
  }
  pthread_mutex_unlock(&owner_lock);
  return rc;
}

static uint64_t current_module(JNIEnv *env) {
  (void)env;
  return call_depth ? atomic_load(&handle) : 0;
}

int guest_prepare(const char *loader, const char *aliases, const char *owner,
                  const char *module, const char *ie_image,
                  const char *recovery_image) {
  if (!ie_image ||
      snprintf(session.ie_image, sizeof session.ie_image, "%s", ie_image) >=
          (int)sizeof session.ie_image ||
      !recovery_image ||
      snprintf(session.recovery_image, sizeof session.recovery_image, "%s",
               recovery_image) >= (int)sizeof session.recovery_image ||
      !loader || !aliases || !owner || !module || !*module || api ||
      snprintf(installed_image, sizeof installed_image, "%s", module) >=
          (int)sizeof installed_image) {
    return EINVAL;
  }
  api = gw_loader_query(GW_LOADER_ABI_V1, sizeof *api);
  if (!api) {
    return ENOSYS;
  }

  int rc = start_owner(loader, aliases, owner);
  if (rc) {
    return rc;
  }
  const struct gw_loader_config config = {
      .transport = {load, close_module, find, current_module},
      .resolve_image = resolve,
      .counters = &counters};
  struct gw_loader_error error = {0};
  if (gw_loader_configure(&config, &error) != GW_OK ||
      gw_loader_activate(&error) != GW_OK) {
    __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM", "configure: %s",
                        error.message);
    return EPROTO;
  }
  return 0;
}

int guest_is_closed(void) {
  uint64_t id = atomic_load(&handle);
  int loads = atomic_load(&counters.loads);
  return api && id && loads && atomic_load(&counters.unloads) == loads &&
         api->module_state(id) == GW_MODULE_STALE;
}

const char *guest_unload_key(void) {
  return unload_key;
}

void guest_evidence(struct guest_evidence *out) {
  *out =
      (struct guest_evidence){.loads = atomic_load(&counters.loads),
                              .finds = atomic_load(&found),
                              .exceptions = atomic_load(&exceptions),
                              .tls_checks = atomic_load(&tls_checks),
                              .finished = atomic_load(&finished),
                              .unloads = atomic_load(&counters.unloads),
                              .active = atomic_load(&counters.active_modules),
                              .peak = atomic_load(&counters.peak_modules),
                              .stale = guest_is_closed(),
                              .errors = atomic_load(&counters.errors),
                              .load_entry = atomic_load(&observed_entry)};
  if (out->stale) {
    out->resident = session.resident;
  }
  for (int i = 0; i < SNAPPY_METHOD_COUNT; ++i) {
    out->calls[i] = atomic_load(&calls[i]);
  }
  out->owner_calls = atomic_load(&owner_calls);
  out->owner_tid = atomic_load(&owner_tid);
  out->owner_x18 = atomic_load(&owner_x18);
  out->dynamic_tls_verified = session.dynamic_tls_verified;
  out->ie_verified = session.ie_verified;
  out->le_verified = session.le_verified;
}

int guest_stop(void) {
  struct gw_loader_error error = {0};
  if (!guest_is_closed()) {
    return EBUSY;
  }
  if (session.codec && owner_command(STOP)) {
    return EPROTO;
  }
  return gw_loader_stop(&error) == GW_OK ? 0 : EPROTO;
}

int64_t guest_zstd_call(JNIEnv *env, struct zstd_call *job) {
  if (!job->src || !job->dst || job->src_size <= 0 || job->dst_size <= 0) {
    fail_call(env);
    return -1;
  }
  void *input = malloc((size_t)job->src_size);
  void *output = malloc((size_t)job->dst_size);
  if (!input || !output) {
    free(input);
    free(output);
    fail_call(env);
    return -1;
  }
  memcpy(input, (const void *)(uintptr_t)job->src, (size_t)job->src_size);

  pthread_mutex_lock(&owner_lock);
  session.zstd_call = *job;
  session.zstd_call.src = (intptr_t)input;
  session.zstd_call.dst = (intptr_t)output;
  int error = command(ZSTD_CALL, NULL);
  if (error == GW_OK) {
    job->result = session.zstd_call.result;
    job->tid = session.zstd_call.tid;
  }
  pthread_mutex_unlock(&owner_lock);

  if (error != GW_OK) {
    /* The owner may still be using the copies after a timeout. Keep them
     * alive through process disposal without retaining any JVM memory. */
    fail_call(env);
    return -1;
  }
  if (job->result > 0 && job->result <= job->dst_size) {
    memcpy((void *)(uintptr_t)job->dst, output, (size_t)job->result);
  }
  free(output);
  free(input);

  int earlier_tid = atomic_load(&owner_tid);
  if (job->result > job->dst_size || job->tid <= 0 || job->tid == gettid() ||
      (earlier_tid && earlier_tid != job->tid)) {
    fail_call(env);
    return -1;
  }
  atomic_store(&owner_tid, job->tid);
  atomic_fetch_add(&owner_calls, 1);
  return job->result;
}

int guest_codec_cycle(unsigned round, int reload) {
  const int zstd = session.codec == CODEC_ZSTD;
  uint64_t id = atomic_load(&handle);
  const int count = zstd ? 4 : 3;
  int total = 0;
  for (int i = 0; i < count; ++i) {
    int invoked = atomic_load(&calls[i]);
    if (!invoked) {
      return EPROTO;
    }
    total += invoked;
  }

  if (!guest_is_closed() || session.resident || !codec_closer_tid ||
      session.carrier.storage || id == previous_handle ||
      admitted_ticket <= previous_ticket ||
      (previous_handle &&
       api->module_state(previous_handle) != GW_MODULE_STALE) ||
      atomic_load(&counters.loads) != (int)round ||
      atomic_load(&counters.active_modules) || atomic_load(&counters.errors) ||
      atomic_load(&found) != (1 << count) - 1 || total != (zstd ? 5 : 3) ||
      atomic_load(&owner_calls) != (zstd ? 2 : 0)) {
    return EPROTO;
  }

  __android_log_print(
      ANDROID_LOG_INFO, "GWEmbedded",
      "CODEC_RETIRED pid=%d tid=%d mode=%s round=%u handle=%llu ticket=%llu "
      "closer=%d calls=%d owner_calls=%d owner_tid=%d resident=0 stale=1",
      getpid(), gettid(), zstd ? "zstd" : "lz4", round, (unsigned long long)id,
      (unsigned long long)admitted_ticket, codec_closer_tid, total,
      atomic_load(&owner_calls), atomic_load(&owner_tid));
  if (reload) {
    previous_ticket = admitted_ticket;
    previous_handle = id;
    codec_closer_tid = 0;
    for (int i = 0; i < count; ++i) {
      atomic_store(&raw[i], NULL);
      atomic_store(&calls[i], 0);
    }
    atomic_store(&found, 0);
    atomic_store(&owner_calls, 0);
    atomic_store(&owner_tid, 0);
    atomic_store(&handle, 0);
    atomic_store(&finished, 0);
  }
  return 0;
}
