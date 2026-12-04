#define _GNU_SOURCE
#include "host-wait-probe.h"
#include "host_wait.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static _Atomic int entered, hidden;
static pthread_t carrier;

static void guest_transport(int number, siginfo_t *info, void *frame) {
  (void)info;
  if (number == SIGUSR1) {
    atomic_fetch_add(&hidden, gw_host_wait_guest_signal(frame));
    atomic_fetch_add(&entered, 1);
    struct timespec delay = {.tv_nsec = HOST_WAIT_HANDLER_NS};
    syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &delay, NULL);
  }
}

static int send_guest(void *unused) {
  (void)unused;
  return pthread_kill(carrier, SIGUSR1);
}

int main(void) {
  assert(gw_host_wait_prepare() == 0);
  struct sigaction transport = {.sa_sigaction = guest_transport,
                                .sa_flags = SA_SIGINFO};
  sigfillset(&transport.sa_mask);
  assert(sigaction(SIGUSR1, &transport, NULL) == 0);
  carrier = pthread_self();

  const struct host_wait_probe probe = {
      .entered = &entered, .hidden = &hidden, .notify = send_guest};
  struct host_wait_report report = {0};
  assert(host_wait_probe_run(&probe, &report) == 0);
  assert(report.cases == HOST_WAIT_PROBE_CASES && report.hidden == 16 &&
         report.visible == 13 && report.readiness == 3);
  printf("host_wait cases=%u guest=%u host=%u readiness=%u\n", report.cases,
         report.hidden, report.visible, report.readiness);
  return 0;
}
