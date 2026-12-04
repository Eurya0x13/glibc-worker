#define _GNU_SOURCE
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

/* The shared object implementing these exports is taken from the mod JAR. */
extern uint64_t XXH64(const void *, size_t, uint64_t);
extern void *XXH64_createState(void);
extern int XXH64_reset(void *, uint64_t);
extern int XXH64_update(void *, const void *, size_t);
extern uint64_t XXH64_digest(const void *);
extern int XXH64_freeState(void *);
extern unsigned char *via_desc(void);
extern int tls_visit(void (*hold)(void));

#define REQUIRE(x)                                                     \
  do {                                                                 \
    if (!(x)) {                                                        \
      static const char msg[] = "Guest stream check failed: " #x "\n"; \
      syscall(SYS_write, STDERR_FILENO, msg, sizeof msg - 1);          \
      _exit(72);                                                       \
    }                                                                  \
  } while (0)

enum { STATES = 12 };

static _Atomic int calls;
static int errno_after_create[3];

static void exercise(unsigned int marker, int streaming, int *create_errno) {
  REQUIRE(XXH64("abc", 3, 0) == UINT64_C(0x44bc2cf5ad770999));
  if (!streaming) {
    return;
  }

  unsigned char message[143];
  for (size_t k = 0; k < sizeof message; k++) {
    message[k] = (unsigned char)(marker + 5 * k);
  }
  void *states[STATES];
  volatile int *current_errno = &errno;
  *current_errno = 197;
  for (int k = 0; k < STATES; k++) {
    states[k] = XXH64_createState();
    REQUIRE(states[k]);
    if (k == 0) {
      *create_errno = *current_errno;
    }
    REQUIRE(XXH64_reset(states[k], marker + k) == 0);
    REQUIRE(XXH64_update(states[k], message, 11) == 0);
  }
  for (int k = STATES - 1; k >= 0; k--) {
    REQUIRE(XXH64_update(states[k], message + 11, sizeof message - 11) == 0);
    REQUIRE(XXH64_digest(states[k]) ==
            XXH64(message, sizeof message, marker + k));
    *current_errno = 921;
    REQUIRE(XXH64_freeState(states[k]) == 0);
    REQUIRE(*current_errno == 921);
  }
}

__attribute__((constructor)) static void owner_control(void) {
  exercise(51, 1, &errno_after_create[0]);
}

int visit(void (*hold)(void)) {
  unsigned int marker = via_desc()[0];
  REQUIRE(marker == 90 || marker == 91);
  exercise(marker, STREAMING, &errno_after_create[1 + marker - 90]);
  atomic_fetch_add(&calls, 1);
  return tls_visit(hold);
}

__attribute__((destructor)) static void count_calls(void) {
  REQUIRE(atomic_load(&calls) == 2);
  if (STREAMING) {
    /* The owner logs after both carriers leave the DSO. Successful malloc may
       alter errno. Observe it separately from the errno-preserving free. */
    printf("stream_create_errno marker=197 owner=%d carriers=%d/%d\n",
           errno_after_create[0], errno_after_create[1], errno_after_create[2]);
  }
  printf("mod_stream owner=1 carriers=2 states_per_call=%d\n",
         STREAMING ? STATES : 0);
  fflush(stdout);
}
