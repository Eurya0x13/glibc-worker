#ifndef GW_BORROWED_ADMISSION_H
#define GW_BORROWED_ADMISSION_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct fb_context;

struct gw_borrowed_carrier_state {
  unsigned calls, loads;
  struct fb_context *reader;
};

struct gw_borrowed_lock_ops {
  void (*lock)(void);
  void (*broadcast)(void);
  void (*unlock)(void);
  void (*bad_leave)(void);
};

struct gw_borrowed_admission {
  _Atomic uint64_t epoch;
  _Atomic unsigned waiters;
  int writer;
  struct fb_context *carriers;
  _Atomic uint64_t *transport_epoch;
  size_t reader_offset;
  const struct gw_borrowed_lock_ops *locks;
};

enum gw_borrowed_mode { GW_BORROWED_READ, GW_BORROWED_WRITE };

enum gw_borrowed_plan {
  GW_BORROWED_ENTERED,
  GW_BORROWED_TRY_LOCKED,
  GW_BORROWED_WAIT_LOCKED,
};

enum gw_borrowed_attempt {
  GW_BORROWED_NO_WAIT,
  GW_BORROWED_BEGIN_WAIT,
  GW_BORROWED_RESUME_WAIT,
};

enum { GW_BORROWED_RETRY = 1 };

#pragma GCC visibility push(hidden)
enum gw_borrowed_plan gw_borrowed_fast_enter(struct gw_borrowed_admission *,
                                             struct gw_borrowed_carrier_state *,
                                             enum gw_borrowed_mode, int wait,
                                             struct fb_context *);
int gw_borrowed_enter_locked(struct gw_borrowed_admission *,
                             struct gw_borrowed_carrier_state *,
                             enum gw_borrowed_mode, enum gw_borrowed_attempt,
                             struct fb_context *);
void gw_borrowed_leave(struct gw_borrowed_admission *,
                       struct gw_borrowed_carrier_state *,
                       enum gw_borrowed_mode);
void gw_borrowed_withdraw(struct gw_borrowed_admission *, struct fb_context *);
uint64_t gw_borrowed_current_epoch(const struct gw_borrowed_admission *,
                                   const struct gw_borrowed_carrier_state *);
#pragma GCC visibility pop

#endif
