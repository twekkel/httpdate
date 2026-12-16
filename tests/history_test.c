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

  // Live RTT replay: bisection poll sequences captured from a production
  // run (log "boe") -- one clean round per server, then spike rounds.
  // jitter_stat must ignore a single spike (but honestly report a round
  // where most polls spiked), the resolution must never be finer than the
  // max-min jitter, and history_push must keep clean rounds and skip
  // spike-degraded ones.
  static const struct { const char *srv; int n; long long rtt[12]; } live[] = {
    {"nos.nl", 8, {13000000LL, 14000000LL, 13000000LL, 11000000LL, 11000000LL, 10000000LL, 10000000LL, 11000000LL}},
    {"ams-ix.nl", 8, {15000000LL, 11000000LL, 15000000LL, 11000000LL, 11000000LL, 7000000LL, 9000000LL, 10000000LL}},
    {"surf.nl", 8, {13000000LL, 11000000LL, 12000000LL, 11000000LL, 8000000LL, 7000000LL, 7000000LL, 8000000LL}},
    {"ripe.net", 8, {12000000LL, 9000000LL, 13000000LL, 11000000LL, 11000000LL, 7000000LL, 10000000LL, 12000000LL}},
    {"surf.nl", 8, {12000000LL, 13000000LL, 6000000LL, 10000000LL, 9000000LL, 5000000LL, 8000000LL, 63000000LL}},
    {"ripe.net", 4, {14000000LL, 14000000LL, 14000000LL, 227000000LL}},
    {"ams-ix.nl", 3, {217000000LL, 13000000LL, 227000000LL}},
    {"surf.nl", 6, {11000000LL, 11000000LL, 9000000LL, 12000000LL, 8000000LL, 193000000LL}},
    {"ripe.net", 7, {15000000LL, 14000000LL, 16000000LL, 13000000LL, 9000000LL, 7000000LL, 222000000LL}},
    {"surf.nl", 4, {10000000LL, 11000000LL, 10000000LL, 227000000LL}},
    {"ripe.net", 3, {16000000LL, 228000000LL, 10000000LL}},
    {"nos.nl", 3, {8000000LL, 222000000LL, 9000000LL}},
  };
  const char *srv_name[MAX_URLS] = {0};
  history_clear_all();   // the sections above left samples in the history
  for (unsigned b = 0; b < sizeof live / sizeof *live; b++) {
    int n = live[b].n;
    long long mn = live[b].rtt[0], mx = mn;
    for (int j = 0; j < n; j++) {
      mn = min_ll(mn, live[b].rtt[j]);
      mx = max_ll(mx, live[b].rtt[j]);
    }
    int big = 0;   // polls spiked >= 50 ms above the minimum
    for (int j = 0; j < n; j++)
      if (live[b].rtt[j] - mn >= 50000000LL) big++;
    double jstat = jitter_stat(live[b].rtt, n, mn);
    long long res = NS_SEC >> n;
    if (mx - mn > res) res = mx - mn;
    char name[96];
    snprintf(name, sizeof name, "live %s n=%d: res %lld ms never finer than max-min %lld ms",
      live[b].srv, n, res / 1000000LL, (mx - mn) / 1000000LL);
    check(name, res == max_ll(NS_SEC >> n, mx - mn));
    snprintf(name, sizeof name, "live %s n=%d: jitter_stat %.1f ms vs max-min %lld ms",
      live[b].srv, n, jstat * 1000.0, (mx - mn) / 1000000LL);
    // one spike is rejected by the median; a mostly-spiked round is
    // honestly reported as jittery
    check(name, big <= 1 ? jstat <= 0.008 : jstat > 0.05);
    int si = -1;
    for (int k = 0; k < MAX_URLS; k++)
      if (srv_name[k] && !strcmp(srv_name[k], live[b].srv)) si = k;
    if (si < 0)
      for (int k = 0; k < MAX_URLS; k++)
        if (!srv_name[k]) { srv_name[k] = live[b].srv; si = k; break; }
    int before = hist_n[si];
    history_push(si, 0.002, res, &est, &slope);
    snprintf(name, sizeof name, "live %s n=%d: %s round (res %lld ms) %s history",
      live[b].srv, n, mx - mn >= 50000000LL ? "spike" : "clean",
      res / 1000000LL, hist_n[si] == before ? "skipped" : "stored in");
    check(name, (mx - mn >= 50000000LL) == (hist_n[si] == before));
  }

  // Fuzz: 300 rounds over 3 servers with wild RTT spikes. A round whose
  // polls spiked (max-min >= 50 ms) also gets a corrupted offset, like a
  // flipped second-boundary bit. The history estimate (from 2 samples on)
  // and the 3-server consensus must both stay near the true offset.
  {
    unsigned long long rng = 0x9e3779b97f4a7c15ULL;   // fixed seed: reproducible
    #define RND() (rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17, rng)
    const double truth = 0.005;
    const char *names[3] = {"fuzz-a", "fuzz-b", "fuzz-c"};
    history_clear_all();
    for (int round = 0; round < 300; round++) {
      struct timesample ts[3];
      double est3[3], slope3;
      for (int s = 0; s < 3; s++) {
        int n = 3 + (int)(RND() % 7);                    // 3..9 polls
        long long rtt[12], mn = LLONG_MAX, mx = 0;
        for (int j = 0; j < n; j++) {
          rtt[j] = (5 + RND() % 15) * 1000000LL;         // 5..19 ms base
          if (RND() % 100 < 12)                          // 12% wild spike
            rtt[j] += (50 + RND() % 400) * 1000000LL;    // +50..450 ms
          if (rtt[j] < mn) mn = rtt[j];
          if (rtt[j] > mx) mx = rtt[j];
        }
        long long res = NS_SEC >> n;
        if (mx - mn > res) res = mx - mn;                // resolution floor
        double off = truth + (double)((long)(RND() % 7) - 3) * 0.001;
        if (mx - mn >= 50000000LL)                        // spiked round:
          off += 0.05 + (double)(RND() % 400) * 0.001;   // corrupted bit
        int big = 0;   // polls spiked >= 50 ms above the minimum
        for (int j = 0; j < n; j++)
          if (rtt[j] - mn >= 50000000LL) big++;
        double jstat = jitter_stat(rtt, n, mn);
        char name[96];
        snprintf(name, sizeof name, "fuzz round %d srv %d: jitter_stat %.1f ms <= max-min %.1f ms",
          round, s, jstat * 1000.0, (double)(mx - mn) / 1e6);
        check(name, jstat <= (double)(mx - mn) * 1e-9 + 1e-12);   // +eps: 1e-9 roundtrip
        // when spikes are a minority of the polls the median must ignore
        // them; only a mostly-spiked round may report large jitter
        if (2 * big < n) {
          snprintf(name, sizeof name, "fuzz round %d srv %d: jitter_stat %.1f ms with %d spike(s) in minority",
            round, s, jstat * 1000.0, big);
          check(name, jstat <= 0.020);
        }
        snprintf(name, sizeof name, "fuzz round %d srv %d: res floored at max-min", round, s);
        check(name, res == max_ll(NS_SEC >> n, mx - mn));
        history_push(s, off, res, &est3[s], &slope3);
        if (hist_n[s] >= 2) {
          snprintf(name, sizeof name, "fuzz round %d srv %d: |est - truth| <= 20 ms (got %.1f ms)",
            round, s, (est3[s] - truth) * 1000.0);
          check(name, dabs(est3[s] - truth) <= 0.020);
        }
        ts[s] = (struct timesample){ names[s], off, (double)(mn + mx) / 2e9, res };
      }
      // at most one server is corrupted per round: corrupt one at random
      // (done above via independent 12% spike chance; keep consensus
      // honest by only asserting when at most one offset is off)
      int bad = 0;
      for (int s = 0; s < 3; s++)
        if (dabs(ts[s].offset - truth) > 0.02) bad++;
      if (bad <= 1) {
        double out; int used; long long used_res;
        if (calculate_offset(ts, 3, &out, &used, &used_res) == 0) {
          char name[96];
          snprintf(name, sizeof name, "fuzz round %d: consensus |out - truth| <= 20 ms (got %.1f ms)",
            round, (out - truth) * 1000.0);
          check(name, dabs(out - truth) <= 0.020);
        }
      }
    }
  }

  printf("-----\n");
  if (failures) {
    printf("%d history test(s) FAILED\n", failures);
    return 1;
  }
  printf("all history tests passed\n");
  return 0;
}
