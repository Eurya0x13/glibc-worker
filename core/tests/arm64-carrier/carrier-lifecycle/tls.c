/* A nonzero offset rules out confusing the module base with the symbol. */
struct region {
  unsigned char padding[128];
  unsigned char value[256 * 1024];
};
__thread struct region trial_bank
    __attribute__((aligned(128))) = {.value = {INITIAL_BYTE}};

unsigned char *via_desc(void) {
  return trial_bank.value;
}
extern __thread struct region local_bank
    __attribute__((alias("trial_bank"), visibility("hidden")));

/* Keep a real DSO frame live until the loader's nonblocking close returns. */
int visit(void (*hold)(void)) {
  hold();
  return trial_bank.value[0];
}
