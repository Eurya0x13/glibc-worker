#include "borrowed_carrier.h"
#include <assert.h>
#include <errno.h>

_Static_assert(sizeof(struct gw_borrowed_carrier) == 104, "lease size");
_Static_assert(offsetof(struct gw_borrowed_carrier, finish) == 64,
               "lease finish ABI");
_Static_assert(offsetof(struct gw_borrowed_carrier, detach) == 72,
               "lease detach ABI");

struct fixture {
  struct gw_borrowed_carrier lease;
  int finish_result, detach_result;
  unsigned finished, detached;
};

static int finish(void *token, uint64_t ticket) {
  struct fixture *test = token;
  assert(ticket == 41 && !test->detached);
  ++test->finished;
  return test->finish_result;
}

static int detach(void *token, uint64_t ticket) {
  struct fixture *test = token;
  assert(ticket == 41 && test->finished == 1);
  ++test->detached;
  return test->detach_result;
}

int main(void) {
  struct fixture test = {0};
  assert(gw_borrowed_carrier_retire(NULL) == EINVAL);
  assert(gw_borrowed_carrier_retire(&test.lease) == EINVAL);
  test.lease = (struct gw_borrowed_carrier){
      .token = &test, .ticket = 41, .finish = finish};
  assert(gw_borrowed_carrier_retire(&test.lease) == ENOTSUP);
  assert(!test.finished && !test.detached);

  test.lease.detach = detach;

  const struct {
    int finish_error, detach_error, result, detaches;
  } cases[] = {
      {EBUSY, 0, EBUSY, 0},    {ESRCH, 0, ESRCH, 0}, {EIO, 0, EOWNERDEAD, 0},
      {0, EIO, EOWNERDEAD, 1}, {0, 0, 0, 1},
  };

  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
    test.finished = test.detached = 0;
    test.finish_result = cases[i].finish_error;
    test.detach_result = cases[i].detach_error;
    assert(gw_borrowed_carrier_retire(&test.lease) == cases[i].result);
    assert(test.finished == 1 && test.detached == (unsigned)cases[i].detaches);
    assert(test.lease.token == &test && test.lease.ticket == 41);
  }
}
