/* Two compiler-selected TLS dialects share this single ELF block. */
#ifdef TRADITIONAL
extern __thread unsigned char cell[];

void *traditional_pointer(void) {
  return cell;
}

static __thread volatile unsigned char local
    __attribute__((tls_model("local-dynamic"))) = 29;

volatile unsigned char *local_pointer(void) {
  return &local;
}
#else
__thread unsigned char cell[1024 * 1024] = {17};

void *descriptor_pointer(void) {
  return cell;
}

void **descriptor(void) {
  void **d;
  __asm__("adrp %0, :tlsdesc:cell\n\tadd %0, %0, :tlsdesc_lo12:cell"
          : "=&r"(d));
  return d;
}
#endif
