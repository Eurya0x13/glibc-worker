/* Test-only V3 callbacks. The compiled wrapper calls these on the Host stack.
 * Keep the SDK's 608-byte scratch storage opaque and track nesting separately.
 * The timing build always uses the unmodified SDK table. */
#include <stdatomic.h>

struct carrier_snapshot {
  struct gw_jni_guest_carrier_v3 *carrier;
  void *frame;
  uintptr_t sp;
  void *domain;
};

static const struct gw_jni_guest_stubs_v3 *sdk_inline;
static struct gw_jni_guest_stubs_v3 probe_inline;
static _Thread_local struct carrier_snapshot snapshots[64];
static _Thread_local unsigned nesting;
static _Atomic unsigned entered, left, nested, broken;

static void *probe_enter(void *binding, JNIEnv *env, uint64_t *regs, void *frame,
                         struct gw_jni_guest_carrier_v3 *carrier) {
  struct carrier_snapshot before = {carrier, frame, carrier->guest_sp, carrier->domain};
  void *target = sdk_inline->enter(binding, env, regs, frame, carrier);
  if (!target) {
    if (before.sp != carrier->guest_sp || before.domain != carrier->domain) broken = 1;
    return NULL;
  }
  if (!carrier->tls || !carrier->domain || !carrier->guest_sp ||
      (carrier->guest_sp & 15) || ((uintptr_t)frame & 15) ||
      (nesting == 0 && (before.sp || before.domain))) broken = 1;
  if (nesting) {
    if (nesting <= 64 && snapshots[nesting - 1].carrier != carrier) broken = 1;
    if (!before.sp || !before.domain || before.sp == carrier->guest_sp) broken = 1;
    nested++;
  }
  if (nesting < 64) snapshots[nesting] = before;
  else broken = 1;
  nesting++;
  entered++;
  return target;
}

static uint64_t probe_leave(void *binding, void *frame, uint64_t result) {
  uint64_t value = sdk_inline->leave(binding, frame, result);
  if (!nesting) {
    broken = 1;
  } else if (--nesting < 64) {
    struct carrier_snapshot before = snapshots[nesting];
    if (before.frame != frame || before.sp != before.carrier->guest_sp ||
        before.domain != before.carrier->domain) broken = 1;
  }
  left++;
  return value;
}

static int check_inline_calls(void) {
  printf("BAMBOO_INLINE_CALLS entered=%u left=%u nested=%u broken=%u\n",
         (unsigned)entered, (unsigned)left, (unsigned)nested, (unsigned)broken);
  return entered && nested && entered == left && !broken ? 0 : EPROTO;
}
