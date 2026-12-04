#include "module.h"
#include <errno.h>
#include <pthread.h>

static thread_local sample *current;
extern "C" void *__dso_handle;
extern "C" int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);
#ifdef GW_CARRIER_COMPAT
extern "C" void gw_compat_run(sample *);

struct unwind_check {
  int &count;

  ~unwind_check() {
    ++count;
  }
};

__attribute__((noinline)) static void raise_value(int &unwound, int value) {
  unwind_check marker{unwound};
  throw value;
}

static int exercise_compat(sample *s) {
  gw_compat_run(s);

  int unwound = 0;
  try {
    raise_value(unwound, 73);
  } catch (int value) {
    return value == 73 && unwound == 1 ? 0 : EPROTO;
  }
  return EPROTO;
}
#endif

static void unexpected(void *) {
  __builtin_trap();
}

static void validate(sample *s) {
  if (s != current || (uintptr_t)__builtin_thread_pointer() != s->physical ||
      (void *)pthread_self() != s->token ||
      s->enter(s->token, s->ticket) != EBUSY ||
      s->finish(s->token, s->ticket) != EBUSY) {
    s->invalid = 1;
  }
}

struct item {
  int order;

  ~item() {
    sample *s = current;
    validate(s);
    if (pthread_getspecific(s->key) != s) {
      s->invalid = 1;
    }
    s->sequence = s->sequence * 10 + order;
  }
};

extern "C" void *life_dso_symbol() {
  return &__dso_handle;
}

extern "C" void life_key_dtor(void *arg) {
  sample *s = (sample *)arg;
  validate(s);
  if (s->sequence != 21 || pthread_getspecific(s->key)) {
    s->invalid = 1;
  }
  if (++s->key_calls == 1 && pthread_setspecific(s->key, s)) {
    s->invalid = 1;
  }
}

extern "C" void life_high_key_dtor(void *arg) {
  sample *s = (sample *)arg;
  validate(s);
  if (s->sequence != 21 || pthread_getspecific(s->high_key) ||
      pthread_getspecific(s->clear_key)) {
    s->invalid = 1;
  }

  if (++s->high_key_calls == 1 && pthread_setspecific(s->high_key, s)) {
    s->invalid = 1;
  }
}

static int exercise_high_keys(sample *s) {
  if (pthread_getspecific(s->clear_key) || pthread_getspecific(s->high_key)) {
    return EINVAL;
  }
  int status = pthread_setspecific(s->high_key, s);
  if (status) {
    return status;
  }
  status = pthread_setspecific(s->clear_key, s);
  if (status) {
    return status;
  }
  if (pthread_getspecific(s->high_key) != s ||
      pthread_getspecific(s->clear_key) != s ||
      pthread_setspecific(s->clear_key, nullptr) ||
      pthread_getspecific(s->clear_key)) {
    return EINVAL;
  }
  return 0;
}

extern "C" int life_run(sample *s) {
  current = s;
  static thread_local item first{1};
  static thread_local item second{2};
  if (first.order + second.order != 3 || pthread_setspecific(s->key, s) ||
      pthread_getspecific(s->key) != s) {
    return EINVAL;
  }
  if (s->check_high_keys) {
    int status = exercise_high_keys(s);
    if (status) {
      return status;
    }
  } else if (pthread_setspecific(s->high_key, s) != ENOTSUP) {
    return EINVAL;
  }

  if (s->check_compat) {
#ifdef GW_CARRIER_COMPAT
    return exercise_compat(s);
#else
    return ENOTSUP;
#endif
  }
  if (s->poison && __cxa_thread_atexit_impl(unexpected, s, s) != ENOTSUP) {
    return EINVAL;
  }
  return 0;
}
