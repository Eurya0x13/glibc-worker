/* A positive DSO control for the two ELF dynamic TLS access dialects. */
static _Thread_local int cells[GW_TLS_WORDS] = {[GW_TLS_WORDS - 1] = 149};

int *gw_test_tls_cell(void) {
  return &cells[GW_TLS_WORDS - 1];
}
