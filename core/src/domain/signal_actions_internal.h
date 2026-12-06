#ifndef GW_SIGNAL_ACTIONS_INTERNAL_H
#define GW_SIGNAL_ACTIONS_INTERNAL_H

#include "signal-actions.h"

enum gw_signal_action_kind {
  GW_SIGNAL_ACTION_DEFAULT,
  GW_SIGNAL_ACTION_IGNORE,
  GW_SIGNAL_ACTION_HANDLER
};

struct gw_signal_action_shape {
  enum gw_signal_action_kind kind;
  int one_shot;
};

/* The native sigaction bytes have different layouts in the two libcs. These
   adapters inspect or copy that data with the writer held by the Zig state. */
struct gw_signal_action_ops {
  uint64_t (*reserved)(const struct gw_signal_targets *);
  int (*pin)(struct gw_signal_target *);
  int (*unpin)(struct gw_signal_target *);
  int (*discard)(struct gw_signal_targets *, int);
  struct gw_signal_publication (*send)(struct gw_signal_targets *, uintptr_t,
                                       int, const siginfo_t *, int,
                                       struct gw_signal_target *);
  int (*deliver)(struct gw_signal_target *, siginfo_t *,
                 enum gw_signal_queue_source *);
  struct gw_signal_action_shape (*shape)(const void *, int, const void *);
  void (*update)(void *, int, const void *, void *, uint64_t);
  struct gw_signal_action_shape (*snapshot)(const void *, int, void *);
  void (*reset)(void *, int);
};

#pragma GCC visibility push(hidden)
void gw_signal_action_state_init(struct gw_signal_action_state *,
                                 struct gw_signal_targets *, uint64_t);
int gw_signal_action_representative(struct gw_signal_action_state *,
                                    struct gw_signal_target *,
                                    const struct gw_signal_action_ops *);
int gw_signal_action_change(struct gw_signal_action_state *, int, const void *,
                            void *, const struct gw_signal_action_ops *);
int gw_signal_action_select(struct gw_signal_action_state *, int, void *,
                            const struct gw_signal_action_ops *);
struct gw_signal_publication gw_signal_action_send(
    struct gw_signal_action_state *, uintptr_t, int, const siginfo_t *,
    const struct gw_signal_action_ops *);
int gw_signal_action_deliver(struct gw_signal_action_state *,
                             struct gw_signal_target *, siginfo_t *,
                             enum gw_signal_queue_source *, void *,
                             const struct gw_signal_action_ops *);
void gw_signal_action_close(struct gw_signal_action_state *,
                            const struct gw_signal_action_ops *);
#pragma GCC visibility pop

_Static_assert(sizeof(struct gw_signal_action_shape) == 8 &&
                   sizeof(struct gw_signal_action_state) == 48 &&
                   offsetof(struct gw_signal_action_state, revision) == 32 &&
                   offsetof(struct gw_signal_actions, state) == 0,
               "Zig signal action state ABI");
#endif
