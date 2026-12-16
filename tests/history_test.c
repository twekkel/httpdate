// Unit test for the sample-history filter and the jitter statistic.
// Compiled and run by tests/run.sh against the real httpdate.c:
//   cc -I. tests/history_test.c log.c utils.c -lcurl
// (-Wno-return-type: the harness renames main, which trips a false warning)
#define main httpdate_main
#include "httpdate.c"
#undef main

static int failures = 0;

static void check(const char *name, bool ok) {
  printf("%s - %s\n", ok ? "ok  " : "FAIL", name);
  if (!ok) failures++;
}

int main(void) {
  double est, slope;
  int i = 0;

  // A +100 ms spike on the newest sample must not move the estimate much,
  // at any history length: median fallback below 5 samples, Theil-Sen
  // evaluated at the median sample time from 5 on
  for (int n = 2; n <= 8; n++) {
    history_clear_all();
    for (int k = 0; k < n; k++) {
      double off = (k == n - 1) ? 0.100 : 0.003 * ((k % 3) - 1);
      history_push(i, off, 1000000, &est, &slope);   // 1 ms resolution
    }
    char name[80];
    snprintf(name, sizeof name,
      "spike on newest sample, n=%d: |est| <= 20 ms (got %.2f ms)", n, est * 1000.0);
    check(name, dabs(est) <= 0.020);
  }

  // A round with a much coarser resolution (jitter-degraded bisection) must
  // not enter the history or move the estimate
  history_clear_all();
  for (int k = 0; k < 6; k++)
    history_push(i, 0.001 * k, 1000000, &est, &slope);
  int before = hist_n[i];
  double est_before = est;
  history_push(i, 0.5, 10000000, &est, &slope);   // +500 ms, 10x coarser res
  check("degraded round (res 10x median) not stored", hist_n[i] == before);
  check("degraded round does not move the estimate", est == est_before);
  history_push(i, 0.002, 1000000, &est, &slope);
  check("clean round after a degraded one is stored", hist_n[i] == before + 1);

  // The regression slope is only meaningful once the Theil-Sen fit is used
  history_clear_all();
  for (int k = 0; k < 4; k++)
    history_push(i, 0.001 * k, 1000000, &est, &slope);
  check("slope is 0 below 5 samples", slope == 0.0);

  // jitter_stat: one spiked RTT must not inflate the jitter (max-min would:
  // 240 ms here)
  long long rtts5[5] = {10000000, 11000000, 10000000, 12000000, 250000000};
  check("jitter_stat ignores one spike (n=5)",
    jitter_stat(rtts5, 5, 10000000) <= 0.002);
  long long rtts3[3] = {10000000, 10000000, 250000000};
  check("jitter_stat ignores one spike (n=3)",
    jitter_stat(rtts3, 3, 10000000) == 0.0);

  printf("-----\n");
  if (failures) {
    printf("%d history test(s) FAILED\n", failures);
    return 1;
  }
  printf("all history tests passed\n");
  return 0;
}
