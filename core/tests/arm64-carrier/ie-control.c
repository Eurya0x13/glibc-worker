/* An initial-exec relocation has one offset for every thread. Return the
 * computed address so the test can classify it without touching bionic TLS. */
static __thread int cell __attribute__((tls_model("initial-exec")));

void *initial_exec_address(void) {
  return &cell;
}
