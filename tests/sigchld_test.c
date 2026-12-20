// Regression test for the SIGCHLD handler: a child that is stopped or
// continued must not clear ntp_pid or set ntp_died; only a real exit may.
// Compiled with -DWITH_NTP against the real httpdate.c:
//   cc -DWITH_NTP -I. tests/sigchld_test.c log.c utils.c ntpd.c -lcurl
#define main httpdate_main
#include "httpdate.c"
#undef main

#include <stdio.h>

static int failures = 0;

static void check(const char *name, bool ok) {
  printf("%s - %s\n", ok ? "ok  " : "FAIL", name);
  if (!ok) failures++;
}

int main(void) {
  pid_t pid = fork();
  if (pid == 0) {
    raise(SIGSTOP);       // stopped until SIGCONT
    _exit(0);             // then exits for real
  }
  ntp_pid = pid;

  // install the handler as start_ntp_server() does
  struct sigaction sa = {0};
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = handle_sigchld;
  sa.sa_flags = SA_NOCLDSTOP;
  sigaction(SIGCHLD, &sa, NULL);

  handle_sigchld(SIGCHLD);   // spurious call: waitpid reaps nothing
  check("spurious SIGCHLD keeps ntp_pid", ntp_pid == (int)pid && !ntp_died);

  sleep(1);                  // child stopped; SA_NOCLDSTOP: no SIGCHLD
  check("stopped child keeps ntp_pid", ntp_pid == (int)pid && !ntp_died);

  kill(pid, SIGCONT);       // child exits now -> real SIGCHLD
  for (int i = 0; i < 20 && !ntp_died; i++)
    usleep(100000);
  check("real exit clears ntp_pid and sets ntp_died", ntp_pid == -1 && ntp_died);

  printf("-----\n");
  if (failures) {
    printf("%d sigchld test(s) FAILED\n", failures);
    return 1;
  }
  printf("all sigchld tests passed\n");
  return 0;
}
