/* Real Host libffi closures and production JNI marshalling, with a small VM/
   RPC test double. This is not an Android or dual-libc execution test. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "binding_table.h"
#include "forward_entry.h"
#include "native_plan.h"
#include "typed_native.h"
#include "resource_limits.h"

static struct full_bridge counters;
struct full_bridge *gw_host_bridge = &counters;
static _Thread_local struct host_context context;
static _Thread_local int ref_calls, batch_calls;
static int exception_pending, register_calls, reject_registration;
static int closure_failure = -1, weak_failure, local_failure,
           unregister_failure;
static size_t registration_weaks;
static int quarantined, context_calls, context_failure, frame_failure,
    reference_failure, rpc_calls, memory_failure;
static const char *exception_class;
static int mutation_probe, mutation_checks, unregister_calls;
static uint64_t rollback_module;
static void *registered_entry;
static uint64_t reverse_owner[4];
static const JNINativeMethod *mutation_methods;

enum scope_action { SCOPE_ENTER, SCOPE_LEAVE };

struct scope_event {
  uint64_t module;
  enum scope_action action;
};

struct registration_scope_trace {
  uint64_t owner, providers[3];
  struct scope_event events[8];
  size_t count;
};

static struct registration_scope_trace *scope_trace;

int gw_dlopen_is_quarantined(void) {
  return quarantined;
}

void gw_dlopen_quarantine(void) {
  quarantined = 1;
}

static size_t allocation_attempts, fail_at = SIZE_MAX, outstanding;
static size_t injected_failures;

int __real_posix_memalign(void **, size_t, size_t);

int __wrap_posix_memalign(void **p, size_t alignment, size_t size) {
  return memory_failure ? 12 : __real_posix_memalign(p, alignment, size);
}

static int fail_metadata, fail_cif, fail_closure_setup;

void *__real_malloc(size_t);

void *__wrap_malloc(size_t size) {
  if (fail_metadata) {
    fail_metadata = 0;
    return NULL;
  }
  return __real_malloc(size);
}

ffi_status __real_ffi_prep_cif(ffi_cif *, ffi_abi, unsigned, ffi_type *,
                               ffi_type **);

ffi_status __wrap_ffi_prep_cif(ffi_cif *c, ffi_abi abi, unsigned n,
                               ffi_type *result, ffi_type **args) {
  return fail_cif ? FFI_BAD_TYPEDEF
                  : __real_ffi_prep_cif(c, abi, n, result, args);
}

typedef void (*closure_entry)(ffi_cif *, void *, void **, void *);
ffi_status __real_ffi_prep_closure_loc(ffi_closure *, ffi_cif *, closure_entry,
                                       void *, void *);

ffi_status __wrap_ffi_prep_closure_loc(ffi_closure *cl, ffi_cif *c,
                                       closure_entry entry, void *user,
                                       void *code) {
  return fail_closure_setup
             ? FFI_BAD_ABI
             : __real_ffi_prep_closure_loc(cl, c, entry, user, code);
}

void *__real_ffi_closure_alloc(size_t, void **);

void *__wrap_ffi_closure_alloc(size_t size, void **code) {
  if (closure_failure == 0) {
    return NULL;
  }
  if (closure_failure > 0) {
    closure_failure--;
  }

  return __real_ffi_closure_alloc(size, code);
}

static jint push_frame(JNIEnv *env, jint capacity) {
  (void)capacity;
  if (frame_failure) {
    fh_throw(env, FB_FAILURE_MEMORY, "test frame allocation failure");
    return JNI_ERR;
  }

  return JNI_OK;
}

static jobject pop_frame(JNIEnv *env, jobject value) {
  (void)env;
  return value;
}

static jboolean same_object(JNIEnv *env, jobject a, jobject b) {
  (void)env;
  return a == b;
}

static jclass find_class(JNIEnv *env, const char *name) {
  (void)env;
  exception_class = name;
  return (jclass)(uintptr_t)1;
}

static jint throw_new(JNIEnv *env, jclass cls, const char *text) {
  (void)env;
  (void)cls;
  (void)text;

  exception_pending = 1;
  return JNI_OK;
}

static jboolean exception_check(JNIEnv *env) {
  (void)env;
  return exception_pending;
}

static void delete_ref(JNIEnv *env, jobject object) {
  (void)env;
  (void)object;
}

static jweak weak_ref(JNIEnv *env, jobject object) {
  (void)env;
  if (weak_failure) {
    exception_pending = 1;
    return NULL;
  }

  registration_weaks++;
  return (jweak)object;
}

static void delete_weak(JNIEnv *env, jweak object) {
  (void)env;
  (void)object;
  assert(registration_weaks);
  registration_weaks--;
}

static jobject local_ref(JNIEnv *env, jobject object) {
  (void)env;
  if (local_failure) {
    exception_pending = 1;
    return NULL;
  }

  return object;
}

static jint register_methods(JNIEnv *env, jclass cls,
                             const JNINativeMethod *methods, jint count) {
  (void)env;
  (void)cls;
  assert(count == 3 && methods[0].fnPtr && methods[2].fnPtr);
  if (scope_trace) {
    assert(scope_trace->count == 4);
  }
  register_calls++;
  registered_entry = methods[0].fnPtr;

  if (mutation_probe == 1) {
    mutation_probe = 0;
    assert(fh_unregister(&context, cls) == JNI_ERR);
    exception_pending = 0;
    assert(fh_register(&context, cls, methods, count) == JNI_ERR);
    exception_pending = 0;
    mutation_checks += 2;
  }

  return reject_registration ? JNI_ERR : JNI_OK;
}

static jint unregister_methods(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  unregister_calls++;

  if (mutation_probe == 2) {
    mutation_probe = 0;
    assert(fh_register(&context, cls, mutation_methods, 3) == JNI_ERR);
    exception_pending = 0;
    assert(fh_unregister(&context, cls) == JNI_ERR);
    exception_pending = 0;
    mutation_checks += 2;
  }

  return unregister_failure ? JNI_ERR : JNI_OK;
}

static const struct JNINativeInterface_ vm = {
    .PushLocalFrame = push_frame,
    .PopLocalFrame = pop_frame,
    .IsSameObject = same_object,
    .FindClass = find_class,
    .ThrowNew = throw_new,
    .ExceptionCheck = exception_check,
    .DeleteLocalRef = delete_ref,
    .NewWeakGlobalRef = weak_ref,
    .DeleteWeakGlobalRef = delete_weak,
    .NewLocalRef = local_ref,
    .RegisterNatives = register_methods,
    .UnregisterNatives = unregister_methods};
static JNIEnv env = &vm;

struct host_context *fh_context(JNIEnv *environment,
                                struct gw_loader_error *error) {
  (void)error;
  context_calls++;
  if (context_failure) {
    fh_throw(environment, FB_FAILURE_MEMORY, "test context capacity failure");
    return NULL;
  }

  context.env = environment;
  return &context;
}

jobject fh_add_ref(struct host_context *c, jobject value, int kind) {
  (void)kind;
  ref_calls++;
  if (reference_failure && value) {
    c->marshal_error = FB_FAILURE_MEMORY;
    fh_throw(c->env, FB_FAILURE_MEMORY, "test token allocation failure");
    return NULL;
  }

  return value;
}

void fh_add_local_args(struct host_context *c, jvalue *args, const int *slots,
                       int count) {
  assert(count >= 2);
  batch_calls++;
  for (int i = 0; i < count; i++) {
    assert((i == 0 || slots[i - 1] < slots[i]) && args[slots[i]].l);
    args[slots[i]].l = fh_add_ref(c, args[slots[i]].l, H_LOCAL);
  }
}

jobject fh_ref(struct host_context *c, jobject value) {
  (void)c;
  return value;
}

void fh_drop_locals(struct host_context *c, int depth) {
  (void)c;
  (void)depth;
}

static int origin_requests, origin_targets, origin_failure = -1;

static struct fb_code_origin test_origin(struct host_context *c,
                                         uintptr_t guest) {
  if (scope_trace) {
    assert(c->module == scope_trace->owner && guest >= 1 && guest <= 3);
    return (struct fb_code_origin){.serial = guest,
                                   .module = scope_trace->providers[guest - 1],
                                   .retention = FB_CODE_INDEPENDENT};
  }

  return (struct fb_code_origin){
      .serial = guest,
      .module = c->module ? c->module : (guest < 4 ? reverse_owner[guest] : 0),
      .retention = c->module ? FB_CODE_DEPENDENCY : FB_CODE_INDEPENDENT};
}

jvalue fh_command(struct host_context *c, int op, uintptr_t guest,
                  const char *signature, jvalue *arguments) {
  assert(op == FB_REGISTRATION_ORIGINS && !guest && !signature);
  const struct fb_registration_origins *query =
      (const struct fb_registration_origins *)arguments[0].l;
  assert(query && query->methods && query->origins && query->count > 0);
  rpc_calls++;
  origin_requests++;
  c->command_error = origin_failure == query->count;
  for (jint i = 0; i < query->count; ++i) {
    if (origin_failure == i) {
      break;
    }
    origin_targets++;
    query->origins[i] = test_origin(c, (uintptr_t)query->methods[i].fnPtr);
  }
  return (jvalue){0};
}

jvalue fh_native_command(struct host_context *c, const struct binding *b,
                         const jvalue *arguments) {
  assert(b->native_shape ==
         (!strcmp(b->sig, "(J)J") ? GW_NATIVE_J_J : GW_NATIVE_FFI));
  rpc_calls++;
  if (b->native_shape == GW_NATIVE_J_J) {
    return (jvalue){.j = arguments[1].j + (jlong)b->guest + (jlong)c->module};
  }

  assert(!strcmp(b->sig, "(I[B[B)J") && arguments[1].i == 73);
  return (jvalue){.j = (arguments[0].l != NULL) |
                       ((arguments[2].l != NULL) << 1) |
                       ((arguments[3].l != NULL) << 2)};
}

static void record_scope(uint64_t module, enum scope_action action) {
  if (scope_trace) {
    assert(scope_trace->count <
           sizeof scope_trace->events / sizeof scope_trace->events[0]);
    scope_trace->events[scope_trace->count++] =
        (struct scope_event){.module = module, .action = action};
  }
}

int gw_loader_scope_enter(uint64_t module) {
  assert(module);
  record_scope(module, SCOPE_ENTER);
  return module != rollback_module;
}

int gw_loader_scope_leave(uint64_t module) {
  assert(module);
  record_scope(module, SCOPE_LEAVE);
  return 1;
}

int gw_loader_fail(struct gw_loader_error *error, int code, const char *text) {
  if (error) {
    error->code = code;
    snprintf(error->message, sizeof error->message, "%s", text);
  }

  return GW_ERROR;
}

static void invoke(struct binding *b) {
  JNIEnv *environment = &env;
  jobject receiver = (jobject)(uintptr_t)9;
  jlong argument = 123, result = 0;
  void *values[] = {&environment, &receiver, &argument};

  assert(b->ffi && b->ffi->cif.arg_types == b->ffi->args);
  assert(b->ffi->cif.nargs == 3 && b->ffi->plan.count == 1);
  ffi_call(&b->ffi->cif, FFI_FN(b->code), &result, values);

  assert(result == argument + (jlong)b->guest + (jlong)b->module);
}

static void native_argument_paths(void) {
  struct binding b = {0};
  assert(fh_binding_prepare(&b, 1, 1, "(I[B[B)J") == GW_BINDING_OK);
  typedef jlong (*native_fn)(JNIEnv *, jobject, jint, jbyteArray, jbyteArray);
  jobject value = (jobject)(uintptr_t)7;

  for (int mask = 0; mask < 8; mask++) {
    jobject receiver = (mask & 1) ? value : NULL;
    jbyteArray key = (mask & 2) ? (jbyteArray)value : NULL;
    jbyteArray data = (mask & 4) ? (jbyteArray)value : NULL;
    int count = (receiver != NULL) + (key != NULL) + (data != NULL);

    ref_calls = batch_calls = 0;
    assert(((native_fn)b.code)(&env, receiver, 73, key, data) == mask);
    assert(ref_calls == count && batch_calls == (count >= 2));
  }

  assert(fh_binding_retire(&b));
}

static void *allocate(void *unused, size_t size, size_t alignment) {
  (void)unused;
  if (allocation_attempts++ == fail_at) {
    injected_failures++;
    return NULL;
  }

  void *memory = NULL;
  if (alignment < sizeof(void *)) {
    alignment = sizeof(void *);
  }
  if (posix_memalign(&memory, alignment, size)) {
    return NULL;
  }

  outstanding++;
  return memory;
}

static void deallocate(void *unused, void *memory) {
  (void)unused;
  assert(outstanding && memory);
  outstanding--;
  free(memory);
}

static int prepare(void *unused, void *object, uint64_t module, uintptr_t guest,
                   const char *signature) {
  (void)unused;
  return fh_binding_prepare(object, module, guest, signature);
}

static int retire(void *unused, void *object) {
  (void)unused;
  return fh_binding_retire(object);
}

static const struct gw_binding_callbacks callbacks = {
    .object_size = sizeof(struct binding),
    .object_alignment = _Alignof(struct binding),
    .signature_capacity = GW_JNI_DESCRIPTOR_MAX + 1,
    .initial_capacity = GW_BINDING_INITIAL_CAPACITY,
    .allocate = allocate,
    .deallocate = deallocate,
    .prepare = prepare,
    .retire = retire};

static struct binding *get(struct gw_binding_store *store, uint64_t module,
                           uintptr_t guest) {
  void *object = NULL;
  int created = 0;

  assert(gw_binding_store_get(store, module,
                              &(struct gw_binding_target){.address = guest},
                              "(J)J", 4, &object, &created) == GW_BINDING_OK);
  return object;
}

static void initial_pool(void) {
  struct gw_binding_store *store = gw_binding_store_create(&callbacks);
  assert(store && gw_binding_store_capacity(store) == 512);
  assert(!atomic_load(&counters.live_closures));

  struct binding *first = NULL;
  for (uint64_t module = 1; module <= 64; module++) {
    for (uintptr_t guest = 1; guest <= 8; guest++) {
      struct binding *b = get(store, module, guest);
      if (!first) {
        first = b;
      }
    }
    assert(gw_binding_store_capacity(store) == 512);
  }
  assert(atomic_load(&counters.live_closures) == 512);
  assert(get(store, 1, 1) == first);
  invoke(first);

  get(store, 64, 9);
  assert(gw_binding_store_capacity(store) == 576);
  invoke(first);

  assert(gw_binding_store_release(store, 2) == GW_BINDING_OK);
  for (uintptr_t guest = 1; guest <= 8; guest++) {
    get(store, 65, guest);
  }
  assert(gw_binding_store_capacity(store) == 576);

  for (uint64_t module = 1; module <= 65; module++) {
    assert(gw_binding_store_release(store, module) == GW_BINDING_OK);
  }
  assert(gw_binding_store_destroy(store) == GW_BINDING_OK && !outstanding);

  for (size_t failure = 0; failure < 24; failure++) {
    fail_at = allocation_attempts + failure;
    store = gw_binding_store_create(&callbacks);
    fail_at = SIZE_MAX;
    if (store) {
      assert(gw_binding_store_destroy(store) == GW_BINDING_OK);
    }
    assert(!outstanding && !atomic_load(&counters.live_closures));
  }
}

static void store_stress(void) {
  struct gw_binding_store *store = gw_binding_store_create(&callbacks);
  assert(store);
  struct binding *first = get(store, 1, 1);
  void *code = first->code;

  for (uintptr_t i = 2; i <= 4096; i++) {
    get(store, 1, i);
    get(store, 2, i);
    if (i % 64 == 0) {
      assert(get(store, 1, 1) == first && first->code == code);
      invoke(first);
    }
  }

  assert(atomic_load(&counters.live_closures) == 8191);
  assert(get(store, 2, 1) != first);

  assert(gw_binding_store_destroy(store) == GW_BINDING_BUSY);
  assert(gw_binding_store_release(store, 2) == GW_BINDING_OK);
  invoke(first);

  atomic_store(&first->active, 1);
  assert(gw_binding_store_release(store, 1) == GW_BINDING_BUSY);
  assert(atomic_load(&counters.live_closures) == 1);
  atomic_store(&first->active, 0);
  invoke(first);
  assert(gw_binding_store_release(store, 1) == GW_BINDING_OK);
  assert(gw_binding_store_destroy(store) == GW_BINDING_OK);
  assert(!outstanding && !atomic_load(&counters.live_closures));
}

static void store_failures(void) {
  const size_t prefixes[] = {0, 12, 64, 512};
  for (size_t p = 0; p < sizeof prefixes / sizeof *prefixes; p++) {
    for (size_t failure = 0; failure < 10; failure++) {
      struct gw_binding_store *store = gw_binding_store_create(&callbacks);
      assert(store);
      struct binding *first = NULL;
      for (size_t i = 1; i <= prefixes[p]; i++) {
        struct binding *b = get(store, 11, i);
        if (!first) {
          first = b;
        }
      }
      fail_at = allocation_attempts + failure;
      void *object = (void *)(uintptr_t)1;
      int created = -1;
      int status = gw_binding_store_get(
          store, 11, &(struct gw_binding_target){.address = prefixes[p] + 1},
          "(J)J", 4, &object, &created);
      fail_at = SIZE_MAX;
      assert(status == GW_BINDING_OK || status == GW_BINDING_MEMORY);
      if (status != GW_BINDING_OK) {
        assert(!object && !created);
      }
      if (first) {
        assert(get(store, 11, 1) == first);
        invoke(first);
      }
      invoke(get(store, 11, prefixes[p] + 1));
      assert(gw_binding_store_release(store, 11) == GW_BINDING_OK);
      assert(gw_binding_store_destroy(store) == GW_BINDING_OK);
      assert(!outstanding && !atomic_load(&counters.live_closures));
    }
  }
  fail_at = allocation_attempts;
  assert(!gw_binding_store_create(&callbacks));
  fail_at = SIZE_MAX;
  assert(injected_failures >= 8);

  struct gw_binding_store *store = gw_binding_store_create(&callbacks);
  void *object = NULL;
  int created;
  closure_failure = 0;
  assert(gw_binding_store_get(store, 12,
                              &(struct gw_binding_target){.address = 1}, "(J)J",
                              4, &object, &created) == GW_BINDING_MEMORY);
  closure_failure = -1;
  assert(!object && !created && !atomic_load(&counters.live_closures));
  get(store, 12, 1);
  char longest[GW_JNI_DESCRIPTOR_MAX + 1];
  longest[0] = '(';
  longest[1] = 'L';
  memset(longest + 2, 'x', sizeof longest - 6);
  memcpy(longest + sizeof longest - 4, ";)J", 4);
  void *other = NULL;
  assert(gw_binding_store_get(
             store, 12, &(struct gw_binding_target){.address = 1}, longest,
             sizeof longest - 1, &other, &created) == GW_BINDING_OK);
  assert(created && other != get(store, 12, 1));
  assert(!strcmp(((struct binding *)other)->sig, longest));
  char too_long[GW_JNI_DESCRIPTOR_MAX + 2];
  memset(too_long, 'I', sizeof too_long - 1);
  too_long[sizeof too_long - 1] = 0;
  assert(gw_binding_store_get(
             store, 12, &(struct gw_binding_target){.address = 2}, too_long,
             sizeof too_long - 1, &object, &created) == GW_BINDING_LIMIT);
  assert(gw_binding_store_discard(store, 12,
                                  &(struct gw_binding_target){.address = 1},
                                  "(J)J", 4) == GW_BINDING_OK);
  assert(gw_binding_store_release(store, 12) == GW_BINDING_OK);
  assert(gw_binding_store_destroy(store) == GW_BINDING_OK && !outstanding);
}

static void *caller(void *object) {
  for (int i = 0; i < 10000; i++) {
    invoke(object);
  }
  return NULL;
}

static void registration_contract(const JNINativeMethod *methods) {
  jclass cls = (jclass)(uintptr_t)7;
  mutation_methods = methods;
  mutation_probe = 1;
  assert(fh_register(&context, cls, methods, 3) == JNI_OK &&
         mutation_checks == 2);

  context.module = 23;
  assert(fh_unregister(&context, cls) == JNI_ERR && exception_pending);
  exception_pending = 0;
  context.module = 22;

  mutation_probe = 2;
  assert(fh_unregister(&context, cls) == JNI_OK && mutation_checks == 4);
  assert(!registration_weaks && atomic_load(&counters.live_closures) == 3);

  context.module = 23;
  assert(fh_register(&context, cls, methods, 3) == JNI_OK);
  int before = unregister_calls;
  assert(release_registrations(&env, 22) == JNI_OK &&
         unregister_calls == before);
  assert(fh_unregister(&context, cls) == JNI_OK);
  release_bindings(23);

  /* Untracked unregister also reserves the class against concurrent publish. */
  mutation_probe = 2;
  assert(fh_unregister(&context, cls) == JNI_OK && mutation_checks == 6);

  context.module = 0;
  reverse_owner[1] = reverse_owner[3] = 24;
  reverse_owner[2] = 25;
  assert(fh_register(&context, cls, methods, 3) == JNI_ERR);
  exception_pending = 0;
  reverse_owner[2] = 0;
  assert(fh_register(&context, cls, methods, 3) == JNI_ERR);
  exception_pending = 0;
  reverse_owner[2] = 24;
  assert(fh_register(&context, cls, methods, 3) == JNI_OK);
  assert(fh_unregister(&context, cls) == JNI_OK);
  release_bindings(24);

  context.module = 22;
  assert(fh_register(&context, cls, methods, 3) == JNI_OK);
}

static void uncertain_unregister(const JNINativeMethod *methods) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    context.module = 31;
    jclass cls = (jclass)(uintptr_t)99999;
    assert(fh_register(&context, cls, methods, 3) == JNI_OK);
    size_t weak = registration_weaks;
    int live = atomic_load(&counters.live_closures);
    unregister_failure = 1;

    assert(fh_unregister(&context, cls) == JNI_ERR && quarantined);
    assert(registration_weaks == weak &&
           atomic_load(&counters.live_closures) == live);
    _exit(
        0); /* Quarantine deliberately retains resources until process exit. */
  }

  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
         !WEXITSTATUS(status));
}

static void rejected_publication(void) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    context = (struct host_context){.env = &env, .module = 31};
    jclass cls = (jclass)(uintptr_t)7;
    JNINativeMethod methods[] = {{"a", "(J)J", (void *)(uintptr_t)1},
                                 {"b", "(J)J", (void *)(uintptr_t)2},
                                 {"c", "(J)J", (void *)(uintptr_t)3}};

    /* A real VM may publish a prefix even when RegisterNatives fails. */
    reject_registration = 1;
    assert(fh_register(&context, cls, methods, 3) == JNI_ERR);
    assert(exception_pending && registered_entry && registration_weaks == 1);
    exception_pending = 0;
    rollback_module = context.module;
    assert(release_registrations(&env, rollback_module) == JNI_OK);
    assert(fh_rollback_bindings(rollback_module) == GW_BINDING_OK);
    assert(!registration_weaks && atomic_load(&counters.live_closures) == 3);

    /* A late VM dispatch uses the old closure after a fresh load reused the
       image address and descriptor. It must stop before acquiring a carrier. */
    struct gw_loader_error error;
    struct binding *live = make_binding(
        32, 1, &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY},
        "(J)J", &error);
    assert(live && live->code != registered_entry);
    invoke(live);
    int prior_contexts = context_calls;
    int prior_calls = rpc_calls;
    typedef jlong (*native_fn)(JNIEnv *, jclass, jlong);
    assert(((native_fn)registered_entry)(&env, cls, 10) == 0);
    assert(exception_pending && context_calls == prior_contexts &&
           rpc_calls == prior_calls);

    release_bindings(32);
    fh_bindings_finish();
    assert(atomic_load(&counters.live_closures) == 3);
    _exit(0); /* The old VM entry remains callable until process disposal. */
  }

  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
         !WEXITSTATUS(status));
}

static void unload_owns_registration(void) {
  const JNINativeMethod methods[] = {{"a", "(J)J", (void *)(uintptr_t)1},
                                     {"b", "(J)J", (void *)(uintptr_t)2},
                                     {"c", "(J)J", (void *)(uintptr_t)3}};
  jclass own = (jclass)(uintptr_t)7;
  jclass other = (jclass)(uintptr_t)8;
  context = (struct host_context){.env = &env, .module = 41};
  assert(fh_register(&context, own, methods, 3) == JNI_OK);
  context.module = 42;
  assert(fh_register(&context, other, methods, 3) == JNI_OK);

  rollback_module = context.module = context.unloading_module = 41;
  int called = unregister_calls;
  assert(fh_unregister(&context, other) == JNI_ERR && exception_pending);
  exception_pending = 0;
  assert(fh_unregister(&context, (jclass)(uintptr_t)9) == JNI_ERR &&
         exception_pending);
  exception_pending = 0;
  assert(unregister_calls == called && registration_weaks == 2);
  assert(fh_unregister(&context, own) == JNI_OK && !exception_pending);
  assert(unregister_calls == called + 1 && registration_weaks == 1 &&
         !context.unload_unbind_failed);

  assert(release_registrations(&env, 41) == JNI_OK &&
         unregister_calls == called + 1);
  assert(release_registrations(&env, 42) == JNI_OK &&
         unregister_calls == called + 2);

  struct binding *binding = make_binding(
      41, 1, &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY}, "(J)J",
      NULL);
  assert(binding);
  int live = atomic_load(&counters.live_closures);
  atomic_store(&binding->active, 1);
  assert(fh_check_bindings(41) == GW_BINDING_BUSY);
  assert(release_bindings(41) == GW_BINDING_BUSY);
  assert(atomic_load(&counters.live_closures) == live);

  atomic_store(&binding->active, 0);
  assert(fh_check_bindings(41) == GW_BINDING_OK);
  assert(release_bindings(41) == GW_BINDING_OK);
  assert(release_bindings(42) == GW_BINDING_OK);
  fh_bindings_finish();
  rollback_module = 0;
}

static void independent_provider(void) {
  struct fb_code_origin origin = {
      .retention = FB_CODE_INDEPENDENT, .module = 50, .serial = 5};
  struct binding *old = make_binding(40, 1, &origin, "(J)J", NULL);
  assert(old);
  invoke(old);

  rollback_module = origin.module;
  origin.module++;
  struct binding *next = make_binding(40, 1, &origin, "(J)J", NULL);
  assert(next && next != old && next->code != old->code);
  int prior_calls = rpc_calls;
  typedef jlong (*native_fn)(JNIEnv *, jobject, jlong);
  assert(((native_fn)old->code)(&env, NULL, 10) == 0);
  assert(rpc_calls == prior_calls && exception_pending);
  exception_pending = 0;
  invoke(next);

  assert(release_bindings(40) == GW_BINDING_OK);
  fh_bindings_finish();
  rollback_module = 0;
}

static void expect_registration_scopes(
    const struct registration_scope_trace *trace, size_t held) {
  const uint64_t attempted[] = {trace->owner, trace->providers[0],
                                trace->providers[1], trace->providers[2]};
  const size_t attempts = sizeof attempted / sizeof attempted[0];
  assert(trace->count == attempts + held);
  for (size_t i = 0; i < attempts; ++i) {
    assert(trace->events[i].action == SCOPE_ENTER &&
           trace->events[i].module == attempted[i]);
  }

  for (size_t i = 0; i < held; ++i) {
    assert(trace->events[attempts + i].action == SCOPE_LEAVE &&
           trace->events[attempts + i].module == attempted[held - 1 - i]);
  }
}

static void partial_provider_registration(void) {
  const JNINativeMethod methods[] = {{"a", "(J)J", (void *)(uintptr_t)1},
                                     {"b", "(J)J", (void *)(uintptr_t)2},
                                     {"c", "(J)J", (void *)(uintptr_t)3}};
  jclass cls = (jclass)(uintptr_t)1234;
  struct registration_scope_trace trace = {.owner = 51,
                                           .providers = {52, 53, 54}};
  context = (struct host_context){.env = &env, .module = trace.owner};
  int published = register_calls;
  int unbound = unregister_calls;
  assert(!registration_weaks && !atomic_load(&counters.live_closures));

  scope_trace = &trace;
  rollback_module = trace.providers[2];
  assert(fh_register(&context, cls, methods, 3) == JNI_ERR);
  expect_registration_scopes(&trace, 3);
  assert(exception_pending &&
         !strcmp(exception_class, "java/lang/IllegalStateException"));
  assert(register_calls == published && unregister_calls == unbound &&
         !registration_weaks && !atomic_load(&counters.live_closures));

  // The failed attempt did not claim the class. A new owner can publish it.
  rollback_module = exception_pending = 0;
  context.module = trace.owner = 55;
  trace.count = 0;
  assert(fh_register(&context, cls, methods, 3) == JNI_OK);
  expect_registration_scopes(&trace, 4);
  scope_trace = NULL;
  assert(register_calls == published + 1 && registration_weaks == 1 &&
         atomic_load(&counters.live_closures) == 3);

  // The provider's registration set is separate from the class owner. Once
  // it retires, the published trampoline rejects calls into the stale image.
  uint64_t provider = trace.providers[0];
  assert(release_registrations(&env, provider) == JNI_OK &&
         unregister_calls == unbound && registration_weaks == 1);
  typedef jlong (*native_fn)(JNIEnv *, jclass, jlong);
  native_fn invoke_registered = (native_fn)registered_entry;
  assert(invoke_registered(&env, cls, 10) == 11 + (jlong)trace.owner);
  int prior_calls = rpc_calls;
  int prior_contexts = context_calls;
  rollback_module = provider;
  assert(invoke_registered(&env, cls, 10) == 0 && exception_pending);
  assert(rpc_calls == prior_calls && context_calls == prior_contexts);

  rollback_module = exception_pending = 0;
  assert(release_registrations(&env, trace.owner) == JNI_OK &&
         unregister_calls == unbound + 1 && !registration_weaks);
  assert(release_bindings(trace.owner) == GW_BINDING_OK);
  fh_bindings_finish();
  assert(!atomic_load(&counters.live_closures));
}

static void production_backend(void) {
  struct gw_loader_error error = {0};
  struct binding *first = make_binding(
      21, 1, &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY}, "(J)J",
      &error);
  assert(first);
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, caller, first));
  const size_t limit = 4096;
  for (size_t i = 2; i <= limit; i++) {
    assert(make_binding(
        21, i, &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY},
        "(J)J", &error));
  }
  assert(!pthread_join(thread, NULL));
  assert(make_binding(21, 1,
                      &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY},
                      "(J)J", &error) == first);
  invoke(first);
  int prior_contexts = context_calls;
  quarantined = 1;
  typedef jlong (*native_fn)(JNIEnv *, jobject, jlong);
  assert(((native_fn)first->code)(&env, NULL, 5) == 0);
  assert(exception_pending && context_calls == prior_contexts &&
         !atomic_load(&first->active));
  quarantined = exception_pending = 0;
  frame_failure = 1;
  int before_rpc = rpc_calls;
  assert(((native_fn)first->code)(&env, NULL, 5) == 0 && exception_pending);
  assert(!strcmp(exception_class, "java/lang/OutOfMemoryError") &&
         rpc_calls == before_rpc);
  frame_failure = exception_pending = 0;
  context.depth = FB_DEPTH + 20;
  invoke(first);
  before_rpc = rpc_calls;
  context.depth = 0;
  struct binding *object = make_binding(
      21, 2, &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY},
      "(Ljava/lang/Object;)J", &error);
  reference_failure = 1;
  typedef jlong (*object_fn)(JNIEnv *, jobject, jobject);
  assert(((object_fn)object->code)(&env, (jobject)(uintptr_t)1,
                                   (jobject)(uintptr_t)2) == 0 &&
         exception_pending);
  assert(!strcmp(exception_class, "java/lang/OutOfMemoryError") &&
         rpc_calls == before_rpc && !context.marshal_error);
  reference_failure = exception_pending = 0;
  struct binding *floating = make_binding(
      21, 3, &(struct fb_code_origin){.retention = FB_CODE_DEPENDENCY}, "()F",
      &error);
  context_failure = 1;
  typedef jfloat (*float_fn)(JNIEnv *, jobject);
  assert(((float_fn)floating->code)(&env, NULL) == 0 && exception_pending);
  assert(!strcmp(exception_class, "java/lang/OutOfMemoryError") &&
         rpc_calls == before_rpc);
  context_failure = exception_pending = 0;
  release_bindings(21);
  assert(!atomic_load(&counters.live_closures));

  context = (struct host_context){.env = &env, .module = 22};
  JNINativeMethod methods[] = {{"a", "(J)J", (void *)(uintptr_t)1},
                               {"b", "(J)J", (void *)(uintptr_t)2},
                               {"c", "(J)J", (void *)(uintptr_t)3}};
  /* An unknown provider at any position or a failed command after filling
     the array must fail the whole registration before VM publication. */
  origin_requests = origin_targets = 0;
  assert(fh_register(&context, (jclass)(uintptr_t)7, NULL, 0) == JNI_OK);
  assert(!origin_requests);
  for (origin_failure = 0; origin_failure <= 3; ++origin_failure) {
    assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_ERR);
    assert(exception_pending && !registration_weaks && !register_calls);
    assert(!atomic_load(&counters.live_closures));
    exception_pending = 0;
  }
  assert(origin_requests == 4 && origin_targets == 6);
  origin_failure = -1;
  memory_failure = 1;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_ERR &&
         exception_pending);
  assert(!strcmp(exception_class, "java/lang/OutOfMemoryError") &&
         !registration_weaks && !register_calls);
  memory_failure = exception_pending = 0;
  weak_failure = 1;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_ERR);
  assert(!registration_weaks && exception_pending);
  weak_failure = exception_pending = 0;
  closure_failure = 1;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_ERR);
  closure_failure = -1;
  assert(!register_calls && exception_pending);
  assert(!atomic_load(&counters.live_closures));
  exception_pending = 0;
  /* A preparation failure must release class ownership too. */
  context.module = 23;
  origin_requests = origin_targets = 0;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_OK);
  assert(origin_requests == 1 && origin_targets == 3);
  for (int i = 0; i < 3; ++i) {
    assert(methods[i].fnPtr == (void *)(uintptr_t)(i + 1));
  }
  release_registrations(&env, 23);
  release_bindings(23);
  context.module = 22;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_OK);
  assert(atomic_load(&counters.live_closures) == 3);
  registration_contract(methods);
  uncertain_unregister(methods);
  // A VM registration error may leave published entries. Retain them until
  // unregister/unload rather than freeing possible VM targets during rollback.
  reject_registration = 1;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_ERR);
  assert(atomic_load(&counters.live_closures) == 3);
  reject_registration = exception_pending = 0;
  const size_t classes = 1024;
  for (size_t i = 1; i < classes; i++) {
    assert(fh_register(&context, (jclass)(uintptr_t)(7 + i), methods, 3) ==
           JNI_OK);
  }
  memory_failure = 1;
  assert(fh_register(&context, (jclass)(uintptr_t)9999, methods, 3) ==
             JNI_ERR &&
         exception_pending);
  assert(!strcmp(exception_class, "java/lang/OutOfMemoryError") &&
         registration_weaks == 1024);
  memory_failure = exception_pending = 0;
  context.module = 23;
  assert(fh_register(&context, (jclass)(uintptr_t)7, methods, 3) == JNI_ERR);
  context.module = 22;
  exception_pending = 0;
  size_t retained_weaks = registration_weaks;
  for (int fail_promotion = 0; fail_promotion < 2; fail_promotion++) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
      int earlier_unbinds = unregister_calls;
      local_failure = fail_promotion;
      unregister_failure = !fail_promotion;
      assert(release_registrations(&env, 22) == JNI_ERR);
      assert(unregister_calls == earlier_unbinds + !fail_promotion);
      assert(registration_weaks == retained_weaks &&
             atomic_load(&counters.live_closures) == 3);
      _exit(0);
    }

    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
           !WEXITSTATUS(status));
  }
  mutation_probe = 2;
  mutation_methods = methods;
  int earlier_checks = mutation_checks;
  assert(release_registrations(&env, 22) == JNI_OK);
  assert(mutation_checks == earlier_checks + 2);
  release_bindings(22);
  fh_bindings_finish();
  assert(!registration_weaks && !atomic_load(&counters.live_closures));
}

static struct native_plan plans[GW_NATIVE_PLAN_CAPACITY];
static int prepare_plan_for_test(struct native_plan *,
                                 const struct gw_jni_plan *);
static const struct native_plan_pool plan_pool = {plans, sizeof plans[0],
                                                  prepare_plan_for_test};

enum plan_fault { PLAN_NORMAL, PLAN_FAIL, PLAN_REENTER };
static _Thread_local enum plan_fault plan_fault;

static int prepare_plan_for_test(struct native_plan *plan,
                                 const struct gw_jni_plan *layout) {
  enum plan_fault action = plan_fault;
  plan_fault = PLAN_NORMAL;
  if (action == PLAN_FAIL) {
    return 5;
  }
  if (action == PLAN_REENTER) {
    struct native_plan scratch, *nested = NULL;
    assert(!gw_guest_native_plan_lookup(layout, &scratch, &nested, &plan_pool));
    assert(nested == &scratch && nested->cif.arg_types == nested->types);
  }

  return prepare_native_plan(plan, layout);
}

static int lookup_native_plan(const char *signature,
                              struct native_plan *scratch,
                              struct native_plan **result) {
  struct gw_jni_plan layout;
  if (gw_jni_parse(signature, &layout) != GW_JNI_VALID) {
    return 4;
  }

  return gw_guest_native_plan_lookup(&layout, scratch, result, &plan_pool);
}

static void guest_plan_publication(void) {
  const char *signature = "(ZJ)D";
  struct native_plan scratch, *plan = NULL;
  plan_fault = PLAN_FAIL;
  assert(lookup_native_plan(signature, &scratch, &plan) == 5 && !plan);

  plan_fault = PLAN_REENTER;
  assert(!lookup_native_plan(signature, &scratch, &plan));
  assert(plan && plan != &scratch && plan->cif.arg_types == plan->types);
  struct native_plan *published = plan;
  assert(!lookup_native_plan(signature, &scratch, &plan) && plan == published);
}

static pthread_barrier_t start_plans;

static void *race_plan(void *unused) {
  (void)unused;
  struct native_plan scratch, *plan;
  pthread_barrier_wait(&start_plans);

  for (int i = 0; i < 100; i++) {
    assert(!lookup_native_plan("(J)J", &scratch, &plan));
    assert(plan->cif.nargs == 3 && plan->cif.arg_types == plan->types);
    assert(plan->types[2] == &ffi_type_sint64);
  }
  return NULL;
}

static void guest_plan_descriptors(void) {
  struct native_plan scratch, *plan;
  const char *invalid[] = {
      "()",     "()VJ",   "()[",     "([V)V",   "([X)V",
      "(V)V",   "()Lfoo", "()L;",    "([[L;)I", "()La//b;",
      "()L/b;", "()La/;", "()La.b;", "()La[b;", "()Ljava/lang/Object;;"};
  for (size_t i = 0; i < sizeof invalid / sizeof *invalid; i++) {
    assert(lookup_native_plan(invalid[i], &scratch, &plan) == 4);
  }

  assert(!lookup_native_plan("([[ILpkg/Outer$Inner;)[[Lpkg/Value;", &scratch,
                             &plan));
  assert(plan->cif.nargs == 4 && plan->cif.rtype == &ffi_type_pointer &&
         plan->types[2] == &ffi_type_pointer &&
         plan->types[3] == &ffi_type_pointer);
}

static jint JNICALL typed_arrays(JNIEnv *e, jobject target, jlong stream,
                                 jbyteArray dst, jint end, jbyteArray src,
                                 jint length) {
  assert(e == &env && target == (jobject)(uintptr_t)19);
  assert(stream == INT64_C(0x7123456789abcdef) && end == -17 && length == 31);
  assert(dst == (jbyteArray)(uintptr_t)11 && src == NULL);
  return -59;
}

static void typed_native_shapes(void) {
#define GW_TYPED_NATIVE(name, ret, args, type, member, params, values) \
  assert(gw_native_shape(sizeof(args) - 1, args, ret) == GW_NATIVE_##name);
#include "typed_native.inc"
#undef GW_TYPED_NATIVE

  struct gw_jni_plan plan;
  assert(gw_jni_parse("(J[BI[BI)I", &plan) == GW_JNI_VALID);
  assert(plan.count == 5 && plan.result == 'I' &&
         !memcmp(plan.types, "JLILI", plan.count));
  assert(gw_jni_parse("(IJDJI)J", &plan) == GW_JNI_VALID);
  assert(plan.count == 5 && plan.result == 'J' &&
         !memcmp(plan.types, "IJDJI", plan.count));

  struct fb_call call = {
      .function = (uintptr_t)typed_arrays,
      .native_shape = GW_NATIVE_I_JLILI,
      .args = {{.l = (jobject)(uintptr_t)19},
               {.j = INT64_C(0x7123456789abcdef)},
               {.l = (jobject)(uintptr_t)11},
               {.i = -17},
               {.l = NULL},
               {.i = 31}},
  };
  assert(gw_invoke_typed_native(&call, &env) && call.result.i == -59);
  call.native_shape = UINT32_MAX;
  assert(!gw_invoke_typed_native(&call, &env));
}

static void descriptor_slot_limits(void) {
  struct gw_jni_plan plan;
  char signature[GW_JNI_MAX_ARGS + 6];
  signature[0] = '(';
  memset(signature + 1, '[', GW_JNI_MAX_ARGS + 1);
  memcpy(signature + GW_JNI_MAX_ARGS + 2, "I)I", 4);
  assert(gw_jni_parse(signature, &plan) == GW_JNI_CAPACITY);
  memcpy(signature + GW_JNI_MAX_ARGS + 1, "I)I", 4);
  assert(gw_jni_parse(signature, &plan) == GW_JNI_VALID);
  assert(plan.count == 1 && plan.types[0] == 'L');

  memset(signature + 1, 'I', GW_JNI_MAX_ARGS - 1);
  memcpy(signature + GW_JNI_MAX_ARGS, "J)V", 4);
  assert(gw_jni_parse(signature, &plan) == GW_JNI_CAPACITY);
  signature[GW_JNI_MAX_ARGS] = 'I';
  assert(gw_jni_parse(signature, &plan) == GW_JNI_VALID);
  assert(plan.count == GW_JNI_MAX_ARGS && plan.result == 'V');
  struct binding b = {0};
  assert(fh_binding_prepare(&b, 1, 1, signature) == GW_BINDING_OK);
  assert(b.ffi->cif.nargs == GW_JNI_MAX_ARGS + 2);
  assert(b.ffi->args[GW_JNI_MAX_ARGS + 1] == &ffi_type_sint32);
  assert(b.ffi->cif.arg_types == b.ffi->args);
  assert(fh_binding_retire(&b) && !b.ffi);
}

static void fallback_setup(void) {
  for (int i = 0; i < 4; ++i) {
    struct binding b = {0};
    fail_metadata = i == 0;
    fail_cif = i == 1;
    closure_failure = i == 2 ? 0 : -1;
    fail_closure_setup = i == 3;
    int status = fh_binding_prepare(&b, 1, 1, "()V");
    assert(status == (i % 2 ? GW_BINDING_FFI : GW_BINDING_MEMORY));
    assert(!b.ffi && !b.code && !atomic_load(&counters.live_closures));
    assert(!fail_metadata);
    fail_cif = fail_closure_setup = 0;
    closure_failure = -1;
    assert(fh_binding_prepare(&b, 1, 1, "()V") == GW_BINDING_OK);
    assert(b.ffi->cif.nargs == 2 && b.ffi->cif.arg_types == b.ffi->args);
    assert(b.ffi->args[0] == &ffi_type_pointer &&
           b.ffi->args[1] == &ffi_type_pointer);
    assert(fh_binding_retire(&b) && !b.ffi);
  }
}

static void guest_plans(void) {
  pthread_t threads[8];
  assert(!pthread_barrier_init(&start_plans, NULL, 8));
  for (unsigned i = 0; i < 8; i++) {
    assert(!pthread_create(&threads[i], NULL, race_plan, NULL));
  }
  for (unsigned i = 0; i < 8; i++) {
    assert(!pthread_join(threads[i], NULL));
  }
  assert(!pthread_barrier_destroy(&start_plans));

  struct native_plan scratch, *first, *plan;
  assert(!lookup_native_plan("(J)J", &scratch, &first));
  assert(first != &scratch);
  assert(lookup_native_plan("invalid", &scratch, &plan) == 4);

  /* Class names do not affect the JNI calling convention. */
  assert(!lookup_native_plan("(Lfoo;)D", &scratch, &plan));
  assert(plan != &scratch);
  struct native_plan *normalized = plan;
  assert(!lookup_native_plan("([I)D", &scratch, &plan));
  assert(plan == normalized);

  /* Distinct layouts fill the bounded cache and fall back to private CIFs. */
  static const char primitives[] = "ZBCSIJFD";
  unsigned private_plans = 0;
  for (unsigned i = 0; i < GW_NATIVE_PLAN_CAPACITY + 1; i++) {
    char signature[] = {'(',
                        primitives[i & 7],
                        primitives[(i >> 3) & 7],
                        i >= 64 ? 'I' : 'J',
                        ')',
                        'F',
                        0};
    assert(!lookup_native_plan(signature, &scratch, &plan));
    assert(plan->cif.nargs == 5 && plan->cif.rtype == &ffi_type_float);
    private_plans += plan == &scratch;
  }
  assert(private_plans && !lookup_native_plan("(J)J", &scratch, &plan));
  assert(plan == first && first->types[2] == &ffi_type_sint64);
}

static void recursive_guards(void) {
  _Atomic int a = 0, b = 0;
  struct gw_binding_guard outer, nested[32], other, again;
  void *thread = NULL;
  gw_host_binding_guard_enter_cached(&a, &a, &outer, &thread);
  assert(thread && gw_host_binding_in_use(&a));
  for (unsigned i = 0; i < 32; ++i) {
    gw_host_binding_guard_enter_cached(&a, &a, &nested[i], &thread);
    assert(!nested[i].node && !nested[i].used_fallback);
  }
  assert(!atomic_load(&a));
  gw_host_binding_guard_enter(&b, &b, &other);
  gw_host_binding_guard_enter_cached(&a, &a, &again, &thread);
  assert(again.node && gw_host_binding_in_use(&b));
  gw_host_binding_guard_leave(&again, &a);
  gw_host_binding_guard_leave(&other, &b);
  assert(!gw_host_binding_in_use(&b));
  for (unsigned i = 32; i > 0; --i) {
    gw_host_binding_guard_leave(&nested[i - 1], &a);
    assert(gw_host_binding_in_use(&a));
  }
  gw_host_binding_guard_leave(&outer, &a);
  assert(!gw_host_binding_in_use(&a));
}

/* Inlined and ordinary entries must publish to the same retirement scan,
 * including duplicate suppression and overflow beyond the fixed stack. */
static void cached_guard_stack(void) {
  _Atomic int active[17] = {0};
  struct gw_binding_guard guards[17], same;
  void *cache = NULL;
  gw_binding_enter_fast(&active[0], &active[0], &guards[0], &cache);
  assert(cache && gw_host_binding_in_use(&active[0]));
  gw_binding_leave_fast(&guards[0], &active[0]);
  for (unsigned i = 0; i < 17; ++i) {
    gw_binding_enter_fast(&active[i], &active[i], &guards[i], &cache);
    if (i < 16) {
      assert(guards[i].node == cache && guards[i].index == i);
      assert(gw_host_binding_in_use(&active[i]));
      gw_binding_enter_fast(&active[i], &active[i], &same, &cache);
      assert(!same.node && !same.used_fallback);
      gw_binding_leave_fast(&same, &active[i]);
    } else {
      assert(guards[i].used_fallback && atomic_load(&active[i]) == 1);
    }
    assert(gw_host_binding_in_use(&active[0]));
  }
  for (int i = 16; i >= 0; --i) {
    gw_binding_leave_fast(&guards[i], &active[i]);
    assert(!atomic_load(&active[i]) && !gw_host_binding_in_use(&active[i]));
  }
  /* The assembly error path unwinds even an inlined guard in Zig. */
  gw_binding_enter_fast(&active[0], &active[0], &guards[0], &cache);
  assert(gw_host_binding_in_use(&active[0]));
  gw_host_binding_guard_enter_cached(&active[1], &active[1], &guards[1], &cache);
  gw_binding_enter_fast(&active[1], &active[1], &same, &cache);
  assert(!same.node && !same.used_fallback);
  gw_host_binding_guard_leave(&same, &active[1]);
  gw_binding_enter_fast(&active[0], &active[0], &guards[2], &cache);
  assert(guards[2].node == cache && guards[2].index == 2);
  gw_host_binding_guard_leave(&guards[2], &active[0]);
  assert(gw_host_binding_in_use(&active[0]));
  assert(gw_host_binding_in_use(&active[1]));
  gw_binding_leave_fast(&guards[1], &active[1]);
  assert(!gw_host_binding_in_use(&active[1]));
  gw_host_binding_guard_leave(&guards[0], &active[0]);
  assert(!gw_host_binding_in_use(&active[0]));
}

struct guard_scan {
  pthread_barrier_t step;
  _Atomic int active;
};

static void *hold_cached_guard(void *opaque) {
  struct guard_scan *scan = opaque;
  struct gw_binding_guard guard;
  void *cache = NULL;
  gw_binding_enter_fast(scan, &scan->active, &guard, &cache);
  gw_binding_leave_fast(&guard, &scan->active);
  gw_binding_enter_fast(scan, &scan->active, &guard, &cache);
  pthread_barrier_wait(&scan->step);
  pthread_barrier_wait(&scan->step);
  gw_binding_leave_fast(&guard, &scan->active);
  pthread_barrier_wait(&scan->step);
  pthread_barrier_wait(&scan->step);
  /* Simulate thread termination with an outstanding cached publication. */
  gw_binding_enter_fast(scan, &scan->active, &guard, &cache);
  return NULL;
}

static void concurrent_guard_scan(void) {
  struct guard_scan scan = {0};
  pthread_t worker;
  assert(!pthread_barrier_init(&scan.step, NULL, 2));
  assert(!pthread_create(&worker, NULL, hold_cached_guard, &scan));
  pthread_barrier_wait(&scan.step);
  assert(gw_host_binding_in_use(&scan));
  pthread_barrier_wait(&scan.step);
  pthread_barrier_wait(&scan.step);
  assert(!gw_host_binding_in_use(&scan));
  pthread_barrier_wait(&scan.step);
  assert(!pthread_join(worker, NULL));
  assert(!gw_host_binding_in_use(&scan));
  assert(!pthread_barrier_destroy(&scan.step));
}

static void arm64_stack_arguments(void) {
  uintptr_t low = 0x10000;
  uintptr_t top = low + 16 * 1024;
  uintptr_t high = top + 4096;
  assert(!gw_arm64_argument_sp(low, high, top, 1));
  assert(!gw_arm64_argument_sp(low, high, top + 16, 3));
  assert(!gw_arm64_argument_sp(low, high, top + 16, 0));
  assert(!gw_arm64_argument_sp(low, high, high + 16, 1));
  assert(!gw_arm64_argument_sp(low, high, high - 1, 1));
  assert(!gw_arm64_argument_sp(low, high, 0, 255));
  assert(!gw_arm64_argument_sp(UINTPTR_MAX - 31, UINTPTR_MAX,
                               UINTPTR_MAX - 15, 1));
  _Alignas(16) uint64_t source[255], dest[258];
  for (int i = 0; i < 255; ++i) source[i] = UINT64_MAX - i;
  for (int slots = 1; slots <= 255; ++slots) {
    size_t bytes = (size_t)((slots + 1) / 2) * 16;
    assert(gw_arm64_argument_sp(low, high, top + bytes, slots) == top);
    assert(!gw_arm64_argument_sp(low, high, top + bytes - 16, slots));
    assert(gw_arm64_argument_sp(low, high, high, slots) == high - bytes);
    memset(dest, 0, sizeof dest);
    gw_arm64_copy_arguments(dest + 2, source, slots);
    assert(!memcmp(dest + 2, source, slots * sizeof *source));
    assert(!dest[1] && !dest[slots + 2]);
  }
}

int main(void) {
  arm64_stack_arguments();
  recursive_guards();
  cached_guard_stack();
  concurrent_guard_scan();
  native_argument_paths();
  guest_plan_descriptors();
  guest_plan_publication();
  typed_native_shapes();
  descriptor_slot_limits();
  fallback_setup();
  guest_plans();
  assert(!gw_binding_store_create(NULL));

  initial_pool();
  store_stress();
  store_failures();
  production_backend();
  rejected_publication();
  unload_owns_registration();
  independent_provider();
  partial_provider_registration();
  assert(atomic_load(&counters.errors) == 1); /* Busy trampoline rejection. */

  printf(
      "{\"result\":\"PASS\",\"backend\":\"%s\","
      "\"store_bindings\":8192,\"production_bindings\":%d,"
      "\"registered_classes\":%d,\"concurrent_calls\":10000,\"oom_cases\":40,"
      "\"injected_failures\":%zu,\"live_closures\":0,"
      "\"initial_capacity\":512,\"shared_modules\":64,\"initial_oom_cases\":24,"
      "\"outstanding_allocations\":0,\"partial_provider_rollback\":true}\n",
      "zig", 4096, 1024, injected_failures);
  return 0;
}
