/* Test-only V3 and V5 callbacks. The compiled wrapper calls these on the Host stack.
 * Keep the SDK's 608-byte scratch storage opaque and track nesting separately.
 * The timing build always uses the unmodified SDK table. */
#include <stdatomic.h>

struct carrier_snapshot {
  struct gw_jni_guest_carrier_v3 *carrier;
  void *frame;
  uintptr_t sp;
  void *domain;
  uintptr_t active_sp;
  void *active_domain;
};

static const struct gw_jni_guest_stubs_v3 *sdk_inline;
static struct gw_jni_guest_stubs_v3 probe_inline;
static _Thread_local struct carrier_snapshot snapshots[64];
static _Thread_local unsigned nesting;
static _Atomic unsigned entered, left, nested, broken;

static void *probe_enter(void *binding, JNIEnv *env, uint64_t *regs, void *frame,
                         struct gw_jni_guest_carrier_v3 *carrier) {
  struct carrier_snapshot before = {
      .carrier = carrier, .frame = frame, .sp = carrier->guest_sp,
      .domain = carrier->domain};
  void *target = sdk_inline->enter(binding, env, regs, frame, carrier);
  if (!target) {
    if (before.sp != carrier->guest_sp || before.domain != carrier->domain) broken = 1;
    return NULL;
  }
  /* V5 publishes the frame only after this callback returns. Validate the
   * published pair at the next nested entry, and the restored pair on leave. */
  memcpy(&before.active_sp, (char *)frame + 8, sizeof before.active_sp);
  memcpy(&before.active_domain, (char *)frame + 16, sizeof before.active_domain);
  if (sdk_inline->base.version == 5) {
    if (carrier->guest_sp != before.sp || carrier->domain != before.domain) broken = 1;
  } else if (carrier->guest_sp != before.active_sp ||
             carrier->domain != before.active_domain) broken = 1;
  if (!carrier->tls || !before.active_domain || !before.active_sp ||
      (before.active_sp & 15) || ((uintptr_t)frame & 15) ||
      (nesting == 0 && (before.sp || before.domain))) broken = 1;
  if (nesting) {
    if (nesting <= 64) {
      const struct carrier_snapshot *outer = &snapshots[nesting - 1];
      if (outer->carrier != carrier || outer->active_sp != before.sp ||
          outer->active_domain != before.domain) broken = 1;
    }
    if (!before.sp || !before.domain || before.sp == before.active_sp) broken = 1;
    nested++;
  }
  if (nesting < 64) snapshots[nesting] = before;
  else broken = 1;
  nesting++;
  entered++;
  return target;
}

static uint64_t probe_leave(void *binding, void *frame, uint64_t result) {
  if (sdk_inline->base.version == 5 && nesting && nesting <= 64) {
    const struct carrier_snapshot *s = &snapshots[nesting - 1];
    if (s->sp != s->carrier->guest_sp || s->domain != s->carrier->domain)
      broken = 1;
  }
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
