#define _GNU_SOURCE
#include "guest_ready_plan.h"
#include "signal-user-copy.h"
#include <assert.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
  assert(!gw_signal_user_copy_prepare());
  const struct gw_ready_plan_ops ops = {
      .copy_out = gw_signal_user_copy_out,
      .copy_revents = gw_signal_user_copy_revents,
  };

  enum { count = 19 };
  struct pollfd input[count], output[count];
  struct gw_ready_table table = {.requested = input};
  for (int i = 0; i < count; ++i) {
    input[i] = (struct pollfd){-1, POLLIN, i};
  }
  for (int n = 0; n <= count; ++n) {
    for (int i = 0; i < count; ++i) {
      output[i] = (struct pollfd){i, POLLOUT, -1};
    }
    table.count = n;
    errno = EDOM;
    assert(!gw_ready_table_copy(&table, output, &ops));
    assert(errno == EDOM);
    for (int i = 0; i < count; ++i) {
      assert(output[i].fd == i && output[i].events == POLLOUT);
      assert(output[i].revents == (i < n ? i : -1));
    }
  }

  /* A readable but unwritable page can be imported by poll. Check faults
   * before, inside and exactly between output batches. */
  size_t page = sysconf(_SC_PAGESIZE);
  char *memory = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(memory != MAP_FAILED);
  for (int prefix = 0; prefix < count; ++prefix) {
    struct pollfd *user = (struct pollfd *)(memory + page) - prefix;
    for (int i = 0; i < count; ++i) {
      user[i] = (struct pollfd){i, POLLOUT, -1};
    }
    assert(!mprotect(memory + page, page, PROT_READ));
    errno = EDOM;
    assert(gw_ready_table_copy(&table, user, &ops) == -EFAULT);
    assert(errno == EDOM);
    for (int i = 0; i < count; ++i) {
      assert(user[i].fd == i && user[i].events == POLLOUT);
      assert(user[i].revents == (i < prefix ? i : -1));
    }
    assert(!mprotect(memory + page, page, PROT_READ | PROT_WRITE));
  }
  assert(!munmap(memory, 2 * page));
  return 0;
}
