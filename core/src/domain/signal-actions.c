#define _GNU_SOURCE
#include "signal_actions_internal.h"
#include <errno.h>
#include <string.h>

static uint64_t target_reserved(const struct gw_signal_targets *targets) {
  return targets->inbox.reserved;
}

static struct gw_signal_action_shape native_shape(const struct sigaction *a) {
  return (struct gw_signal_action_shape){
      .kind = a->sa_handler == SIG_DFL   ? GW_SIGNAL_ACTION_DEFAULT
              : a->sa_handler == SIG_IGN ? GW_SIGNAL_ACTION_IGNORE
                                         : GW_SIGNAL_ACTION_HANDLER,
      .one_shot = (a->sa_flags & SA_RESETHAND) != 0,
  };
}

static struct gw_signal_action_shape inspect(const void *state, int number,
                                             const void *input) {
  const struct gw_signal_actions *actions = state;
  return native_shape(input ? input : &actions->current[number].action);
}

static void update(void *state, int number, const void *input, void *previous,
                   uint64_t revision) {
  struct gw_signal_actions *actions = state;
  struct gw_signal_action *entry = &actions->current[number];
  if (previous) {
    *(struct sigaction *)previous = entry->action;
  }
  if (input) {
    *entry =
        (struct gw_signal_action){*(const struct sigaction *)input, revision};
  }
}

static struct gw_signal_action_shape snapshot(const void *state, int number,
                                              void *output) {
  const struct gw_signal_actions *actions = state;
  struct gw_signal_action *selected = output;
  *selected = actions->current[number];
  return native_shape(&selected->action);
}

static void reset(void *state, int number) {
  struct gw_signal_actions *actions = state;
  /* Linux resets only the handler. Retain flags, mask and registration ID. */
  actions->current[number].action.sa_handler = SIG_DFL;
}

static const struct gw_signal_action_ops ops = {
    .reserved = target_reserved,
    .pin = gw_signal_target_pin,
    .unpin = gw_signal_target_unpin,
    .discard = gw_signal_targets_discard,
    .send = gw_signal_targets_send_filtered,
    .deliver = gw_signal_target_deliver,
    .shape = inspect,
    .update = update,
    .snapshot = snapshot,
    .reset = reset,
};

void gw_signal_actions_init(struct gw_signal_actions *actions,
                            struct gw_signal_targets *targets,
                            uint64_t reserved) {
  memset(actions->current, 0, sizeof actions->current);
  gw_signal_action_state_init(&actions->state, targets, reserved);
}

int gw_signal_actions_representative(struct gw_signal_actions *actions,
                                     struct gw_signal_target *target) {
  if (!target || target->registry != actions->state.targets) {
    return EINVAL;
  }
  return gw_signal_action_representative(&actions->state, target, &ops);
}

int gw_signal_actions_change(struct gw_signal_actions *actions, int number,
                             const struct sigaction *input,
                             struct sigaction *previous) {
  /* Copy before writing previous so act == oldact works. */
  struct sigaction next;
  if (input) {
    next = *input;
  }
  return gw_signal_action_change(&actions->state, number, input ? &next : NULL,
                                 previous, &ops);
}

int gw_signal_actions_select(struct gw_signal_actions *actions, int number,
                             struct gw_signal_action *selected) {
  return gw_signal_action_select(&actions->state, number, selected, &ops);
}

struct gw_signal_publication gw_signal_actions_send(
    struct gw_signal_actions *actions, uintptr_t key, int tid,
    const siginfo_t *information) {
  return gw_signal_action_send(&actions->state, key, tid, information, &ops);
}

int gw_signal_actions_deliver(struct gw_signal_actions *actions,
                              struct gw_signal_target *target,
                              struct gw_signal_delivery *delivery) {
  if (!delivery || !target || target->registry != actions->state.targets) {
    return -EINVAL;
  }
  return gw_signal_action_deliver(&actions->state, target,
                                  &delivery->information, &delivery->source,
                                  &delivery->selected, &ops);
}

void gw_signal_actions_close(struct gw_signal_actions *actions) {
  gw_signal_action_close(&actions->state, &ops);
}
