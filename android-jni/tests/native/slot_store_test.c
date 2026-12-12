/* Production reference logic with a VM test double; storage fault injection
   uses the real private ABI. Android execution is covered separately. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_internal.h"
#include "slot_store.h"
#include "resource_limits.h"

static struct full_bridge counters;
struct full_bridge *gw_host_bridge = &counters;
jclass gw_host_helper_class;
jmethodID gw_host_describe_method, gw_host_declaring_method;
static size_t attempts, fail_at = SIZE_MAX, outstanding, failures, weak_count;
static int collected, pending_exception, string_releases;
static const char *reflection_signature;
static size_t same_calls;

static void *allocate(void *context, size_t size, size_t alignment) {
  (void)context;
  if (attempts++ == fail_at) {
    failures++;
    return NULL;
  }

  void *p;
  if (alignment < sizeof(void *)) {
    alignment = sizeof(void *);
  }
  if (posix_memalign(&p, alignment, size)) {
    return NULL;
  }

  outstanding++;
  return p;
}

static void deallocate(void *context, void *memory) {
  (void)context;
  assert(memory && outstanding);
  outstanding--;
  free(memory);
}
static struct gw_slot_config config = {.object_size = 32,
                                       .object_alignment = 16,
                                       .owner_count = 3,
                                       .initial_capacity = 192,
                                       .generation_max = UINT32_MAX,
                                       .allocate = allocate,
                                       .deallocate = deallocate};

static void storage_failures(void) {
  for (size_t fault = 0; fault < 48; fault++) {
    attempts = 0;
    fail_at = fault;
    struct gw_slot_store *s = gw_slot_create(&config);
    uint64_t tokens[160] = {0};

    if (s) {
      for (size_t i = 0; i < 160; i++) {
        uint64_t *p = gw_slot_insert(s, (int)(i % 3), 0, &tokens[i]);
        if (p) {
          *p = i + 1;
        } else {
          assert(!tokens[i]);
          fail_at = SIZE_MAX;
          p = gw_slot_insert(s, (int)(i % 3), 0, &tokens[i]);
          assert(p);
          *p = i + 1;
        }
      }

      assert(!gw_slot_destroy(s));
      for (size_t i = 0; i < 160; i++) {
        assert(*(uint64_t *)gw_slot_get(s, tokens[i]) == i + 1);
        assert(gw_slot_erase(s, tokens[i]));
        assert(!gw_slot_get(s, tokens[i]) && !gw_slot_erase(s, tokens[i]));
      }

      for (int owner = 0; owner < 3; owner++) {
        uint64_t token = 123;
        assert(!gw_slot_last_owned(s, owner, 0, &token) && !token);
      }

      assert(gw_slot_destroy(s));
    }

    fail_at = SIZE_MAX;
    assert(!outstanding);
  }

  assert(failures >= 8);
}

static void generations_and_owners(void) {
  struct gw_slot_config c = config;
  c.generation_max = 2;
  c.initial_capacity = 64;
  struct gw_slot_store *s = gw_slot_create(&c);
  assert(s);
  uint64_t stale[128];
  for (size_t i = 0; i < 128; i++) {
    assert(gw_slot_insert(s, 1, 0, &stale[i]));
    assert(gw_slot_index_insert(s, stale[i], 1, 7));
    assert(gw_slot_erase(s, stale[i]));
    assert(!gw_slot_index_candidate(s, 1, 7, 0) && !gw_slot_index_at(s, 0));
    for (size_t j = 0; j <= i; j++) {
      assert(!gw_slot_get(s, stale[j]));
    }
  }
  uint64_t token;
  void *p = gw_slot_insert(s, 1, 0, &token);
  assert(p && (uint32_t)token > 64);
  assert(gw_slot_erase(s, token));
  assert(gw_slot_destroy(s) && !outstanding);

  s = gw_slot_create(&config);
  uint64_t tokens[160];
  void *first = NULL;
  for (size_t i = 0; i < 160; i++) {
    void *object = gw_slot_insert(s, (int)(i % 3), 0, &tokens[i]);
    assert(object);
    if (!i) {
      first = object;
    }
    assert(gw_slot_get(s, tokens[0]) == first);
  }
  for (size_t i = 1; i < 160; i += 2) {
    assert(gw_slot_erase(s, tokens[i]));
  }
  size_t seen = 0;
  for (int owner = 0; owner < 3; owner++) {
    while (gw_slot_last_owned(s, owner, 0, &token)) {
      assert(gw_slot_erase(s, token));
      seen++;
    }
  }
  assert(seen == 80 && gw_slot_destroy(s) && !outstanding);
  token = 123;
  assert(!gw_slot_insert(NULL, -1, 0, &token) && !token);
  assert(!gw_slot_create(NULL));
  c = config;
  c.object_size = SIZE_MAX - 15;
  s = gw_slot_create(&c);
  if (s) {
    assert(!gw_slot_insert(s, -1, 0, &token));
    assert(gw_slot_destroy(s));
  }
  assert(!outstanding);
}

/* Rollback must leave neither a secondary key nor dense membership behind,
   including failures growing collision vectors and both hash tables. */
static void index_failures(void) {
  for (size_t fault = 0; fault < 64; fault++) {
    struct gw_slot_store *s = gw_slot_create(&config);
    assert(s);
    uint64_t tokens[160];
    fail_at = attempts + fault;
    for (size_t i = 0; i < 160; i++) {
      if (!gw_slot_insert(s, -1, 0, &tokens[i])) {
        fail_at = SIZE_MAX;
        assert(gw_slot_insert(s, -1, 0, &tokens[i]));
      }
      if (!gw_slot_index_insert(s, tokens[i], (int)(i % 2), i % 8)) {
        assert(!gw_slot_index_at(s, i));
        uint64_t stale = tokens[i];
        assert(gw_slot_erase(s, stale) && !gw_slot_get(s, stale));
        fail_at = SIZE_MAX;
        assert(gw_slot_insert(s, -1, 0, &tokens[i]));
        assert(tokens[i] != stale);
        assert(gw_slot_index_insert(s, tokens[i], (int)(i % 2), i % 8));
      }
      assert(gw_slot_index_at(s, i) == tokens[i]);
      size_t before = attempts;
      assert(!gw_slot_index_insert(s, tokens[i], 77, 88));
      assert(attempts == before);
    }
    fail_at = SIZE_MAX;
    for (size_t i = 0; i < 160; i++) {
      int found = 0;
      uint64_t token;
      for (size_t n = 0;
           (token = gw_slot_index_candidate(s, (int)(i % 2), i % 8, n)); n++) {
        assert(gw_slot_get(s, token));
        found += token == tokens[i];
      }
      assert(found == 1);
    }
    for (size_t i = 0; i < 160; i += 2) {
      assert(gw_slot_erase(s, tokens[i]));
      assert(!gw_slot_index_insert(s, tokens[i], 0, 0));
    }
    uint64_t token;
    size_t remaining = 0;
    while ((token = gw_slot_index_at(s, 0))) {
      assert(gw_slot_erase(s, token));
      remaining++;
    }
    assert(remaining == 80 && !gw_slot_index_candidate(s, 1, 1, 0));
    assert(gw_slot_destroy(s) && !outstanding);
  }
}

static void index_growth(void) {
  struct gw_slot_store *s = gw_slot_create(&config);
  assert(s);
  uint64_t tokens[4096];
  for (size_t i = 0; i < 4096; i++) {
    assert(gw_slot_insert(s, -1, 0, &tokens[i]));
    assert(gw_slot_index_insert(s, tokens[i], (int)(i % 2), i));
  }
  assert(!gw_slot_destroy(s));
  for (size_t i = 4096; i-- > 0;) {
    assert(gw_slot_index_candidate(s, (int)(i % 2), i, 0) == tokens[i]);
    assert(!gw_slot_index_candidate(s, (int)(i % 2), i, 1));
    assert(gw_slot_erase(s, tokens[i]));
    assert(!gw_slot_index_candidate(s, (int)(i % 2), i, 0));
  }
  assert(!gw_slot_index_at(s, 0) && gw_slot_destroy(s) && !outstanding);
}

static void initial_reservations(void) {
  const size_t sizes[] = {GW_HANDLE_INITIAL_CAPACITY,
                          GW_REGISTRATION_INITIAL_CAPACITY};
  for (size_t variant = 0; variant < 2; variant++) {
    struct gw_slot_config c = config;
    c.initial_capacity = sizes[variant];
    struct gw_slot_store *s = gw_slot_create(&c);
    assert(s && gw_slot_capacity(s) == sizes[variant]);
    uint64_t *tokens = calloc(sizes[variant] + 1, sizeof *tokens);
    assert(tokens);

    size_t before = attempts;
    void *first = NULL;
    for (size_t i = 0; i < sizes[variant]; i++) {
      void *p = gw_slot_insert(s, -1, 0, &tokens[i]);
      assert(p);
      if (!i) {
        first = p;
      }
    }

    assert(attempts == before); /* No allocation while the reserve has room. */
    assert(gw_slot_insert(s, -1, 0, &tokens[sizes[variant]]));
    assert(attempts > before && gw_slot_capacity(s) == sizes[variant] + 64);
    assert(gw_slot_get(s, tokens[0]) == first);

    for (size_t i = 0; i <= sizes[variant]; i++) {
      assert(gw_slot_erase(s, tokens[i]));
    }

    size_t peak = gw_slot_capacity(s);
    before = attempts;
    uint64_t reused;
    assert(gw_slot_insert(s, -1, 0, &reused) && gw_slot_capacity(s) == peak &&
           attempts == before);
    assert(gw_slot_erase(s, reused) && gw_slot_destroy(s) && !outstanding);
    free(tokens);

    if (!variant) {
      const size_t faults[] = {0, 1, 128, 256, 512};
      for (size_t i = 0; i < sizeof faults / sizeof *faults; i++) {
        fail_at = attempts + faults[i];
        s = gw_slot_create(&c);
        fail_at = SIZE_MAX;
        assert(!s && !outstanding);
      }
    }
  }
}

static void frame_retirement(void) {
  struct gw_slot_store *s = gw_slot_create(&config);
  uint64_t outer, removed, inner, found;
  assert(s && gw_slot_insert(s, 0, 1, &outer));
  assert(gw_slot_insert(s, 0, 1, &removed));

  /* A failed deeper reservation must not change the deepest live frame. */
  fail_at = attempts;
  assert(!gw_slot_insert(s, 0, 37, &inner) && !inner);
  fail_at = SIZE_MAX;
  assert(!gw_slot_last_owned(s, 0, 2, &found) && !found);

  assert(gw_slot_insert(s, 0, 37, &inner));
  assert(gw_slot_erase(s, removed));
  assert(gw_slot_last_owned(s, 0, 2, &found) && found == inner);
  assert(gw_slot_erase(s, inner));
  assert(!gw_slot_last_owned(s, 0, 2, &found));
  assert(gw_slot_last_owned(s, 0, 1, &found) && found == outer);
  assert(gw_slot_erase(s, outer) && gw_slot_destroy(s) && !outstanding);
}

static void dynamic_owners(void) {
  struct gw_slot_store *s = gw_slot_create(&config);
  uint64_t first, expanded, last;
  void *stable = gw_slot_insert(s, 1, 0, &first);
  assert(stable && gw_slot_insert(s, 1024, 0, &expanded));
  uint64_t found;
  assert(gw_slot_last_owned(s, 1024, 0, &found) && found == expanded);

  fail_at = attempts;
  assert(!gw_slot_insert(s, 8192, 0, &last) && !last);
  fail_at = SIZE_MAX;

  assert(gw_slot_get(s, first) == stable && gw_slot_get(s, expanded));
  assert(gw_slot_insert(s, 8192, 0, &last));
  assert(gw_slot_erase(s, expanded) && gw_slot_erase(s, first) &&
         gw_slot_erase(s, last));
  assert(gw_slot_destroy(s) && !outstanding);
}

struct vm_class {
  int identity;
};

static struct host_context *reenter_weak;
static jobject reentered_id;

static jweak new_weak(JNIEnv *env, jobject object) {
  (void)env;

  if (reenter_weak) {
    struct host_context *context = reenter_weak;
    reenter_weak = NULL;
    reentered_id =
        fh_add_id(context, (void *)(uintptr_t)42, H_FIELD, "J", (jclass)object);
  }

  struct vm_class *weak = malloc(sizeof *weak);
  assert(weak);
  *weak = *(struct vm_class *)object;
  weak_count++;
  return (jweak)weak;
}

static void delete_weak(JNIEnv *env, jweak weak) {
  (void)env;
  assert(weak_count);
  weak_count--;
  free(weak);
}

static jboolean same_object(JNIEnv *env, jobject a, jobject b) {
  (void)env;
  same_calls++;
  int ai = a ? ((struct vm_class *)a)->identity : 0;
  int bi = b ? ((struct vm_class *)b)->identity : 0;

  if (collected && ai == 1) {
    ai = 0;
  }
  if (collected && bi == 1) {
    bi = 0;
  }

  return ai == bi;
}

static jobject describe_member(JNIEnv *env, jclass cls, jmethodID method, ...) {
  (void)env;
  (void)cls;
  (void)method;
  return (jobject)reflection_signature;
}

static const char *get_chars(JNIEnv *env, jstring value, jboolean *copy) {
  (void)env;
  (void)copy;
  return (const char *)value;
}

static void release_chars(JNIEnv *env, jstring value, const char *text) {
  (void)env;
  (void)value;
  (void)text;
  string_releases++;
}

static jboolean has_exception(JNIEnv *env) {
  (void)env;
  return pending_exception;
}

static jclass error_class(JNIEnv *env, const char *name) {
  (void)env;
  assert(!strcmp(name, "java/lang/IllegalArgumentException") ||
         !strcmp(name, "java/lang/IllegalStateException") ||
         !strcmp(name, "java/lang/OutOfMemoryError"));

  return (jclass)(uintptr_t)1;
}

static jint throw_error(JNIEnv *env, jclass cls, const char *message) {
  (void)env;
  (void)cls;
  (void)message;

  pending_exception = 1;
  return JNI_OK;
}

static void delete_local(JNIEnv *env, jobject object) {
  (void)env;
  (void)object;
}
static const struct JNINativeInterface_ vm = {
    .NewWeakGlobalRef = new_weak,
    .DeleteWeakGlobalRef = delete_weak,
    .IsSameObject = same_object,
    .CallStaticObjectMethod = describe_member,
    .GetStringUTFChars = get_chars,
    .ReleaseStringUTFChars = release_chars,
    .ExceptionCheck = has_exception,
    .FindClass = error_class,
    .ThrowNew = throw_error,
    .DeleteLocalRef = delete_local};
static JNIEnv env = &vm;

static void references(void) {
  struct host_context contexts[2] = {{.env = &env, .id = 0},
                                     {.env = &env, .id = 1}};
  size_t count = 32768;
  jobject *tokens = calloc(count, sizeof *tokens);
  assert(tokens);
  for (size_t i = 0; i < count; i++) {
    struct host_context *c = &contexts[i % 2];
    c->local_depth = (int)(i % 3) + 1;
    tokens[i] = fh_add_ref(c, (jobject)(uintptr_t)(i + 1), H_LOCAL);
    assert(tokens[i]);
    assert(fh_ref(c, tokens[i]) == (jobject)(uintptr_t)(i + 1));
  }
  assert(atomic_load(&counters.live_local) == (int)count);

  assert(!fh_ref(&contexts[1], tokens[0]));
  assert(!fh_id(&contexts[0], tokens[0], H_METHOD));
  fh_drop_token(tokens[123]);
  assert(!fh_ref(&contexts[1], tokens[123]));
  fh_drop_locals(&contexts[0], 2);
  for (size_t i = 0; i < count; i += 2) {
    if (i % 3 == 0) {
      assert(fh_ref(&contexts[0], tokens[i]) == (jobject)(uintptr_t)(i + 1));
    }
  }
  fh_drop_locals(&contexts[0], 0);
  assert(atomic_load(&counters.live_local) == (int)(count / 2 - 1));
  fh_drop_locals(&contexts[1], 0);
  assert(!atomic_load(&counters.live_local));
  jobject global = fh_add_ref(&contexts[0], (jobject)(uintptr_t)71, H_GLOBAL);
  jobject weak = fh_add_ref(&contexts[0], (jobject)(uintptr_t)72, H_WEAK);
  assert(global && weak &&
         fh_ref(&contexts[1], global) == (jobject)(uintptr_t)71);
  assert(atomic_load(&counters.live_global) == 1 &&
         atomic_load(&counters.live_weak) == 1);
  fh_drop_token(global);
  fh_drop_token(weak);
  assert(!atomic_load(&counters.live_global) &&
         !atomic_load(&counters.live_weak));
  struct vm_class a = {1}, alias = {1}, b = {2};
  size_t comparisons = same_calls;
  char signature[] = "(I)I";
  jobject method = fh_add_id(&contexts[0], (void *)(uintptr_t)17, H_METHOD,
                             signature, (jclass)&a);
  signature[1] = 'L';
  jvalue args[] = {{.i = 37}}, decoded[FB_ARGS];
  contexts[0].marshal_error = 0;
  assert(fh_decode(&contexts[0], method, (jobject)args, 'A', decoded));
  assert(decoded[0].i == 37);
  assert(fh_cached_primitive_method(&contexts[0], method, args) ==
         (jmethodID)(uintptr_t)17);
  assert(!fh_cached_primitive_method(&contexts[0], method, NULL));
  assert(same_calls == comparisons);
  assert(method && fh_add_id(&contexts[1], (void *)(uintptr_t)17, H_METHOD,
                             "(I)I", (jclass)&alias) == method);
  assert(same_calls == comparisons + 1);
  jobject other = fh_add_id(&contexts[0], (void *)(uintptr_t)17, H_METHOD,
                            "(I)I", (jclass)&b);
  jobject field =
      fh_add_id(&contexts[0], (void *)(uintptr_t)17, H_FIELD, "I", (jclass)&a);
  assert(other && other != method && field && field != method &&
         weak_count == 3);
  assert(same_calls == comparisons + 2);
  assert(fh_id(&contexts[0], method, H_METHOD) == (void *)(uintptr_t)17);
  for (unsigned i = 0; i < 2; i++) {
    assert(fh_id(&contexts[i], field, H_FIELD) == (void *)(uintptr_t)17);
    assert(fh_id(&contexts[i], field, H_FIELD) == (void *)(uintptr_t)17);
    assert(!fh_id(&contexts[i], field, H_METHOD));
  }
  char too_long[GW_JNI_DESCRIPTOR_MAX + 2];
  memset(too_long, 'I', sizeof too_long - 1);
  too_long[sizeof too_long - 1] = 0;
  assert(!fh_add_id(&contexts[0], (void *)(uintptr_t)18, H_METHOD, too_long,
                    (jclass)&a));
  assert(weak_count == 3);
  collected = 1;
  comparisons = same_calls;
  sweep_ids(&env, 0);
  assert(same_calls == comparisons + 3);
  assert(!fh_cached_primitive_method(&contexts[0], method, args));
  assert(weak_count == 1 && !fh_id(&contexts[0], method, H_METHOD));
  assert(!fh_id(&contexts[0], field, H_FIELD));
  assert(!fh_id(&contexts[1], field, H_FIELD));
  assert(fh_id(&contexts[0], other, H_METHOD) == (void *)(uintptr_t)17);
  struct vm_class replacement = {3};
  jobject reused = fh_add_id(&contexts[0], (void *)(uintptr_t)17, H_METHOD,
                             "(I)I", (jclass)&replacement);
  assert(reused && reused != method && reused != field && reused != other &&
         weak_count == 2);
  assert(fh_add_id(&contexts[0], (void *)(uintptr_t)17, H_METHOD, "(I)I",
                   (jclass)&replacement) == reused);
  jobject replacement_field = fh_add_id(&contexts[0], (void *)(uintptr_t)18,
                                        H_FIELD, "J", (jclass)&replacement);
  assert(replacement_field && replacement_field != field);
  assert(fh_id(&contexts[1], replacement_field, H_FIELD) ==
         (void *)(uintptr_t)18);
  assert(!fh_id(&contexts[1], field, H_FIELD));
  sweep_ids(&env, 1);
  assert(!fh_id(&contexts[1], replacement_field, H_FIELD));
  assert(!weak_count && !atomic_load(&counters.id_cache_weak));
  free(tokens);
  assert(pending_exception);
  pending_exception = 0;
}

static void reentrant_id_publication(void) {
  struct host_context context = {.env = &env};
  struct vm_class clazz = {4};
  reenter_weak = &context;
  jobject token =
      fh_add_id(&context, (void *)(uintptr_t)42, H_FIELD, "J", (jclass)&clazz);
  assert(token && token == reentered_id && weak_count == 1);
  assert(fh_cached_id(&context, (void *)(uintptr_t)42, H_FIELD, "J",
                      (jclass)&clazz) == token);
  sweep_ids(&env, 1);
  assert(!weak_count && !atomic_load(&counters.id_cache_weak));
}

static void method_parameters(void) {
  struct host_context c = {.env = &env};
  struct vm_class clazz = {3};
  char signature[FB_ARGS + 4];
  signature[0] = '(';
  memset(signature + 1, 'I', FB_ARGS);
  memcpy(signature + 1 + FB_ARGS, ")V", 3);
  jobject id =
      fh_add_id(&c, (void *)(uintptr_t)50, H_METHOD, signature, (jclass)&clazz);
  jvalue args[FB_ARGS], decoded[FB_ARGS];
  for (int i = 0; i < FB_ARGS; i++) {
    args[i].i = i + 1;
  }
  assert(id && fh_decode(&c, id, (jobject)args, 'A', decoded));
  assert(!fh_cached_primitive_method(&c, id, args));
  for (int i = 0; i < FB_ARGS; i++) {
    assert(decoded[i].i == args[i].i);
  }

  id = fh_add_id(&c, (void *)(uintptr_t)49, H_METHOD, "()I", (jclass)&clazz);
  assert(id && fh_id(&c, id, H_METHOD));
  /* A matching cache index alone must never authorize a direct VM call. */
  jobject collision = (jobject)((uintptr_t)id ^ GW_METHOD_CACHE_SLOTS);
  assert(fh_token_cache_index(id, GW_METHOD_CACHE_SLOTS) ==
         fh_token_cache_index(collision, GW_METHOD_CACHE_SLOTS));
  assert(!fh_cached_primitive_method(&c, collision, NULL));
  assert(fh_cached_primitive_method(&c, id, NULL) == (jmethodID)(uintptr_t)49);

  /* The VM identity may still be needed for reflection even if the
     descriptor is unavailable or cannot be used to marshal a call. */
  const char *invalid[] = {NULL,        "",     "(IX)V", "()",
                           "(I)Vextra", "()[V", "()L;"};
  for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
    void *value = (void *)(uintptr_t)(51 + i);
    id = fh_add_id(&c, value, H_METHOD, invalid[i], (jclass)&clazz);
    assert(id && fh_id(&c, id, H_METHOD) == value);
    assert(!fh_cached_primitive_method(&c, id, args));
    assert(!fh_decode(&c, id, (jobject)args, 'A', decoded));
    assert(c.marshal_error == FB_FAILURE_ARGUMENT);
    c.marshal_error = pending_exception = 0;
  }
  sweep_ids(&env, 1);
  assert(!weak_count);
}

static int decode_varargs(struct host_context *c, jobject method, jvalue *out,
                          ...) {
  va_list args;
  va_start(args, out);
  int ok = fh_decode(c, method, (jobject)&args, 'V', out);
  va_end(args);
  return ok;
}

static void decode_references(void) {
  struct host_context owner = {.env = &env}, other = {.id = 1, .env = &env};
  struct vm_class clazz = {4};
  jobject method = fh_add_id(&owner, (void *)(uintptr_t)19, H_METHOD,
                             "([BI[CLx;Lx;Lx;)V", (jclass)&clazz);
  jobject value = (jobject)(uintptr_t)73;
  jobject local = fh_add_ref(&owner, value, H_LOCAL);
  jobject global = fh_add_ref(&other, value, H_GLOBAL);
  jobject weak = fh_add_ref(&other, value, H_WEAK);
  jobject foreign = fh_add_ref(&other, value, H_LOCAL);
  jobject stale = fh_add_ref(&owner, value, H_GLOBAL);
  fh_drop_token(stale);
  jvalue args[] = {{.l = local},  {.i = 19},   {.l = NULL},
                   {.l = global}, {.l = weak}, {.l = local}};
  jvalue out[FB_ARGS];

  for (int variant = 0; variant < 2; variant++) {
    int ok = variant ? decode_varargs(&owner, method, out, local, 19,
                                      (jobject)NULL, global, weak, local)
                     : fh_decode(&owner, method, (jobject)args, 'A', out);
    assert(ok && out[0].l == value && out[1].i == 19 && !out[2].l);
    assert(!fh_cached_primitive_method(&owner, method, args));
    assert(out[3].l == value && out[4].l == value && out[5].l == value);
  }

  /* Resolve valid neighbors even when other arguments are stale, belong to
     another context, or represent an ID. Preserve the pending exception. */
  args[0].l = stale;
  args[2].l = foreign;
  args[5].l = method;
  int errors = atomic_load(&counters.errors);
  pending_exception = 1;
  assert(!fh_decode(&owner, method, (jobject)args, 'A', out));
  assert(!out[0].l && !out[2].l && !out[5].l);
  assert(out[3].l == value && out[4].l == value);
  assert(owner.marshal_error == FB_FAILURE_STATE && pending_exception);
  assert(atomic_load(&counters.errors) == errors + 3);
  pending_exception = 0;

  fh_drop_locals(&owner, 0);
  fh_drop_locals(&other, 0);
  fh_drop_token(global);
  fh_drop_token(weak);
  sweep_ids(&env, 1);
  assert(!weak_count);
}

static void reflection_boundaries(void) {
  struct host_context c = {.env = &env};
  struct vm_class owner = {1};
  char text[GW_JNI_DESCRIPTOR_MAX + 2];
  size_t length = GW_JNI_DESCRIPTOR_MAX;
  text[0] = '(';
  text[1] = 'L';
  memset(text + 2, 'I', length - 5);
  memcpy(text + length - 3, ";)I", 4);
  reflection_signature = text;

  jobject value = fh_add_reflected_method(
      &c, (jmethodID)(uintptr_t)1, (jobject)(uintptr_t)1, (jclass)&owner);
  assert(value && !pending_exception && string_releases == 1);
  jvalue args[] = {{.l = NULL}}, decoded[FB_ARGS];
  assert(fh_decode(&c, value, (jobject)args, 'A', decoded) && !decoded[0].l);

  text[length - 3] = 'I';
  memcpy(text + length - 2, ";)I", 4);
  value = fh_add_reflected_method(&c, (jmethodID)(uintptr_t)2,
                                  (jobject)(uintptr_t)1, (jclass)&owner);
  assert(!value && pending_exception && string_releases == 2);
  pending_exception = 0;
  sweep_ids(&env, 1);
}

int main(void) {
  storage_failures();
  generations_and_owners();
  index_failures();
  index_growth();
  initial_reservations();
  frame_retirement();
  dynamic_owners();
  references();
  reentrant_id_publication();
  method_parameters();
  decode_references();
  reflection_boundaries();

  printf(
      "{\"result\":\"PASS\",\"backend\":\"%s\",\"references\":%u,"
      "\"oom_cases\":48,\"injected_failures\":%zu,\"generation_exhaustion\":"
      "true,\"initial_handles\":16384,\"initial_registrations\":256,"
      "\"initial_oom_cases\":5,"
      "\"owner_swap_remove\":true,\"index_oom_cases\":64,\"indexed_growth\":"
      "4096,"
      "\"class_identity_and_id_reuse\":true,\"outstanding_allocations\":%zu,"
      "\"weak_"
      "refs\":%zu}\n",
      "zig", 32768u, failures, outstanding, weak_count);
  return 0;
}
