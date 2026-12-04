/* Exceed the loader's optional static TLS surplus to select the real
 * dynamic descriptor. Only the GNU owner executes it in this experiment. */
static __thread unsigned char region[262144] = {13};

unsigned char *late_region(void) {
  return region;
}
