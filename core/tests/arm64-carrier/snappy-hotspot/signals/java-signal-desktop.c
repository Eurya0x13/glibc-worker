#define _GNU_SOURCE
#include "java-signal-window.h"
#include "signal-stack.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static _Atomic int phase;
static _Atomic uintptr_t interrupted;
static pthread_t carrier;

static void receive(int number, siginfo_t *info, void *frame) {
  if (number == SIGWINCH && info->si_code == SI_TKILL &&
      atomic_load(&phase) == 1) {
    atomic_store(&interrupted, gw_signal_interrupted_pc(frame));
    atomic_store(&phase, 2);
  }
}

static void *send_signal(void *unused) {
  (void)unused;
  for (int i = 0; i < 3000; ++i) {
    if (atomic_load(&phase) == 1) {
      assert(pthread_kill(carrier, SIGWINCH) == 0);
      return NULL;
    }
    usleep(1000);
  }
  abort();
}

int main(int argc, char **argv) {
  assert(argc >= 2 && argc <= 4);
  int interpreted = 0, native = 0;
  for (int i = 2; i < argc; ++i) {
    if (!strcmp(argv[i], "--interpreted")) {
      interpreted = 1;
    } else {
      assert(!strcmp(argv[i], "--native-control"));
      native = 1;
    }
  }

  char classpath[4096];
  int n =
      snprintf(classpath, sizeof classpath, "-Djava.class.path=%s", argv[1]);
  assert(n > 0 && (size_t)n < sizeof classpath);
  JavaVMOption options[] = {
      {.optionString = classpath},
      {.optionString = "-Xcheck:jni"},
      {.optionString = interpreted ? "-Xint" : "-Xbatch"}};
  JavaVMInitArgs args = {
      .version = JNI_VERSION_1_6,
      .nOptions = sizeof options / sizeof *options,
      .options = options,
  };
  JavaVM *vm;
  JNIEnv *env;
  assert(JNI_CreateJavaVM(&vm, (void **)&env, &args) == JNI_OK);

  struct java_signal_window window = {0};
  assert(java_signal_prepare(&window, env, &phase, interpreted) == 0);
  const struct sigaction action = {.sa_sigaction = receive,
                                   .sa_flags = SA_SIGINFO};
  struct sigaction prior;
  assert(sigaction(SIGWINCH, &action, &prior) == 0);
  carrier = pthread_self();

  pthread_t sender;
  if (native) {
    atomic_store(&phase, 1);
    assert(pthread_kill(carrier, SIGWINCH) == 0);
    assert(atomic_load(&phase) == 2);
    atomic_store(&phase, 0);
  } else {
    assert(pthread_create(&sender, NULL, send_signal, NULL) == 0);
  }

  struct java_signal_evidence evidence = {0};
  assert(java_signal_execute(&window, &evidence.checksum) == 0);
  if (!native) {
    assert(pthread_join(sender, NULL) == 0);
    assert(atomic_load(&phase) == 2);
  }
  uintptr_t pc = atomic_load(&interrupted);
  assert(pc);
  int observed = java_signal_finish(&window, pc, &evidence);
  assert(observed == (native ? ENOENT : 0));

  printf("mode=%s pc=%lx range=%lx-%lx checksum=%016llx native_control=%d\n",
         interpreted ? "interpreted" : "compiled", (unsigned long)pc,
         (unsigned long)evidence.begin, (unsigned long)evidence.end,
         (unsigned long long)evidence.checksum, native);
  assert(sigaction(SIGWINCH, &prior, NULL) == 0);
  assert((*vm)->DestroyJavaVM(vm) == JNI_OK);
  return 0;
}
