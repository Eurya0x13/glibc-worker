#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include "domain_runtime.h"
#include "borrowed_reader.h"

static struct fb_context first, second, writer_reader;
static pthread_barrier_t waiting, writing, release_writer;
static _Atomic int reached_wait;

static void rendezvous(pthread_barrier_t *barrier) {
  int status = pthread_barrier_wait(barrier);
  assert(!status || status == PTHREAD_BARRIER_SERIAL_THREAD);
}

int __real_pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);

int __wrap_pthread_cond_wait(pthread_cond_t *changed, pthread_mutex_t *gate) {
  if (!atomic_exchange(&reached_wait, 1)) {
    /* The retirement writer has registered its interest while holding the
       gate. A reader can now release without a sleep or a lost notification. */
    rendezvous(&waiting);
  }
  return __real_pthread_cond_wait(changed, gate);
}

static void *retirement(void *unused) {
  (void)unused;
  assert(gw_domain_loader_begin() == EBUSY);
  assert(!gw_domain_loader_epoch());
  assert(!gw_domain_loader_wait());

  uint64_t epoch = gw_domain_loader_epoch();
  assert(epoch & 1);
  assert(atomic_load(&session.borrowed_tls_epoch) == epoch);
  assert(!gw_domain_loader_begin() && gw_domain_loader_epoch() == epoch);
  assert(!gw_domain_call_begin(&writer_reader));
  assert(atomic_load(&writer_reader.borrowed_active));
  gw_domain_call_end();
  gw_domain_loader_end();
  assert(gw_domain_loader_epoch() == epoch);

  rendezvous(&writing);
  rendezvous(&release_writer);
  gw_domain_loader_end();
  assert(!gw_domain_loader_epoch() &&
         !atomic_load(&session.borrowed_tls_epoch));
  return NULL;
}

static void *warm_reader(void *unused) {
  (void)unused;
  assert(!gw_domain_call_begin(&second));
  assert(atomic_load(&second.borrowed_active) && !gw_domain_loader_epoch());
  gw_domain_call_end();
  return NULL;
}

enum { READERS = 4, ROUNDS = 20000 };
static struct fb_context racers[READERS];
static pthread_barrier_t start;
static _Atomic int active_readers, writer_active;

static void *race_reader(void *arg) {
  struct fb_context *ctx = arg;
  assert(!gw_domain_call_begin(ctx));
  gw_domain_call_end();
  rendezvous(&start);
  for (unsigned n = 0; n < ROUNDS;) {
    int result = gw_domain_call_begin(ctx);
    if (result == EBUSY) {
      assert(!atomic_load(&ctx->borrowed_active));
      sched_yield();
      continue;
    }
    assert(!result);
    atomic_fetch_add(&active_readers, 1);
    assert(!atomic_load(&writer_active));
    assert(!gw_domain_call_begin(ctx));
    gw_domain_call_end();
    assert(atomic_load(&ctx->borrowed_active));
    assert(!atomic_load(&writer_active));
    atomic_fetch_sub(&active_readers, 1);
    gw_domain_call_end();
    assert(!atomic_load(&ctx->borrowed_active));
    n++;
  }
  return NULL;
}

static void race_admission(void) {
  pthread_t readers[READERS];
  assert(!pthread_barrier_init(&start, NULL, READERS + 1));
  for (int i = 0; i < READERS; i++) {
    assert(!pthread_create(&readers[i], NULL, race_reader, &racers[i]));
  }
  rendezvous(&start);
  for (int i = 0; i < 256; i++) {
    assert(!gw_domain_loader_wait());
    atomic_store(&writer_active, 1);
    assert(!atomic_load(&active_readers));
    assert(gw_domain_loader_epoch() & 1);
    atomic_store(&writer_active, 0);
    gw_domain_loader_end();
  }
  for (int i = 0; i < READERS; i++) assert(!pthread_join(readers[i], NULL));
  assert(!pthread_barrier_destroy(&start));
}

int main(void) {
  assert(!gw_domain_call_begin(NULL));
  gw_domain_call_end();
  assert(!gw_domain_loader_begin() && !gw_domain_loader_epoch());
  gw_domain_loader_end();

  gw_jni_startup.required = GW_DOMAIN_CAP_BORROWED;
  assert(!gw_domain_call_begin(&second));
  gw_domain_call_end();
  assert(atomic_load(&second.borrowed_registered));

  assert(!gw_domain_call_begin(&first));
  assert(!gw_domain_call_begin(&first));
  gw_domain_call_end();
  assert(atomic_load(&first.borrowed_active));
  /* The current thread's own read lease permits a nested load. */
  assert(!gw_domain_loader_begin() && (gw_domain_loader_epoch() & 1));
  gw_domain_loader_end();
  assert(atomic_load(&first.borrowed_active) && !gw_domain_loader_epoch());

  assert(!pthread_barrier_init(&waiting, NULL, 2));
  assert(!pthread_barrier_init(&writing, NULL, 2));
  assert(!pthread_barrier_init(&release_writer, NULL, 2));
  pthread_t writer, reader;
  assert(!pthread_create(&writer, NULL, retirement, NULL));
  rendezvous(&waiting);

  /* A queued writer cannot keep the reader epoch closed. */
  assert(!pthread_create(&reader, NULL, warm_reader, NULL));
  assert(!pthread_join(reader, NULL));
  assert(!atomic_load(&second.borrowed_active));
  gw_domain_call_end();

  rendezvous(&writing);
  assert(!atomic_load(&first.borrowed_active));
  assert(gw_domain_call_begin(&first) == EBUSY);
  assert(gw_domain_loader_begin() == EBUSY);
  assert(!gw_domain_loader_epoch());
  rendezvous(&release_writer);
  assert(!pthread_join(writer, NULL));

  assert(!gw_domain_call_begin(&first));
  gw_domain_call_end();
  assert(atomic_load(&first.borrowed_registered) &&
         !atomic_load(&first.borrowed_active));
  assert(!pthread_barrier_destroy(&waiting));
  assert(!pthread_barrier_destroy(&writing));
  assert(!pthread_barrier_destroy(&release_writer));
  int expedited = gw_binding_barrier_ready();
  race_admission();
  /* No carriers are active. Repeat with the same registered contexts on
     the sequentially consistent path, even on kernels with membarrier. */
  atomic_store(&gw_binding_membarrier_state, 1);
  race_admission();
  printf("{\"result\":\"PASS\",\"borrowed_epoch_admission\":true,"
         "\"expedited\":%d,\"reads\":%d,\"writes\":512}\n",
         expedited, READERS * ROUNDS * 2);
}
