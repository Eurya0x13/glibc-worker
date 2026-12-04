struct region {
  unsigned char padding[128], value[256 * 1024];
};
extern __thread struct region trial_bank;

unsigned char *via_gd(void) {
  return trial_bank.value;
}
