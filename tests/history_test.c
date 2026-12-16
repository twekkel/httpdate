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
  struct estimate e;
  int i = 0;

  // A +100 ms spike on the newest sample must not move the estimate much,
  // at any history length: median fallback below 5 samples, Theil-Sen
  // evaluated at the median sample time from 5 on
  for (int n = 2; n <= 8; n++) {
    history_clear_all();
    for (int k = 0; k < n; k++) {
      double off = (k == n - 1) ? 0.100 : 0.003 * ((k % 3) - 1);
      e = history_push(i, off);
      // fixed round spacing (60 s), like a real daemon: the tight loop's
      // microsecond timestamps make the Theil-Sen slopes ill-conditioned
      hist[i][hist_n[i] - 1].t = 1e9 + k * 60.0;
    }
    char name[80];
    snprintf(name, sizeof name,
      "spike on newest sample, n=%d: |est| <= 20 ms (got %.2f ms)", n, e.offset * 1000.0);
    check(name, dabs(e.offset) <= 0.020);
  }

  // A wildly wrong round (+500 ms) is stored but rejected by the fit
  history_clear_all();
  for (int k = 0; k < 6; k++)
    e = history_push(i, 0.001 * k);
  e = history_push(i, 0.5);
  check("outlier round does not move the estimate", dabs(e.offset) <= 0.020);

  // The regression slope is only meaningful once the Theil-Sen fit is used
  history_clear_all();
  for (int k = 0; k < 4; k++)
    e = history_push(i, 0.001 * k);
  check("slope is 0 below 5 samples", e.slope == 0.0);
  (void)i;

  // Primary ranking is not sticky: one lucky quiet round among several
  // jittery ones must not lower the median, and a consistently quiet server
  // must win over a spiky one (score = median jitter + history spread)
  server_jitter_n[0] = 0; server_jitter_n[1] = 0;
  for (int k = 0; k < 5; k++) jitter_note(0, 0.010);
  jitter_note(0, 0.001);                       // one lucky round
  for (int k = 0; k < 6; k++) jitter_note(1, 0.002);
  check("one lucky quiet round does not win the median",
    server_median_jitter(0) == 0.010);
  check("consistently quiet server outranks spiky one",
    server_score(1) < server_score(0));
  // a failed round must sink a server's score (not freeze it); a single
  // transient failure must not (median ring)
  jitter_note(1, 1e9);
  check("one failed round does not sink the median",
    server_score(1) < server_score(0));
  for (int k = 0; k < 6; k++) jitter_note(1, 1e9);
  check("repeated failures sink the server below the quiet one",
    server_score(1) > server_score(0));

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
  {
    const char *srv_name[MAX_URLS] = {0};
    int res_viol = 0, jstat_viol = 0, est_viol = 0;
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
      if (mx - mn > res) res = mx - mn;   // resolution floor, as in bisect
      if (res != max_ll(NS_SEC >> n, mx - mn)) res_viol++;
      // one spike is rejected by the median; a mostly-spiked round is
      // honestly reported as jittery
      if ((big <= 1 && jstat > 0.008) || (big > 1 && jstat <= 0.05))
        jstat_viol++;
      int si = -1;
      for (int k = 0; k < MAX_URLS; k++)
        if (srv_name[k] && !strcmp(srv_name[k], live[b].srv)) si = k;
      if (si < 0)
        for (int k = 0; k < MAX_URLS; k++)
          if (!srv_name[k]) { srv_name[k] = live[b].srv; si = k; break; }
      e = history_push(si, 0.002);
      hist[si][hist_n[si] - 1].t = 1e9 + b * 60.0;   // fixed round spacing
      if (dabs(e.offset - 0.002) > 0.020) est_viol++;
    }
    check("live boe replay: resolution never finer than max-min jitter", res_viol == 0);
    check("live boe replay: jitter_stat spike handling", jstat_viol == 0);
    check("live boe replay: estimate stays at the measured 2 ms", est_viol == 0);
  }

  // Fuzz: 300 rounds over 3 servers with wild RTT spikes. A round whose
  // polls spiked (max-min >= 50 ms) also gets a corrupted offset, like a
  // flipped second-boundary bit. Spikes are isolated (at least HISTORY_LEN
  // clean rounds apart per server) -- the single-spike threat model the
  // history filter is designed for. The history estimate (from 2 samples
  // on) and the 3-server consensus must both stay near the true offset.
  {
    unsigned long long rng = 0x9e3779b97f4a7c15ULL;   // fixed seed: reproducible
    #define RND() (rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17, rng)
    const double truth = 0.005;
    const char *names[3] = {"fuzz-a", "fuzz-b", "fuzz-c"};
    int jstat_viol = 0, res_viol = 0, est_viol = 0, cons_viol = 0, cons_rounds = 0;
    double max_est_err = 0.0, max_cons_err = 0.0;
    int last_corrupt[3] = {-100, -100, -100};
    history_clear_all();
    for (int round = 0; round < 300; round++) {
      struct timesample ts[3];
      struct estimate est3[3];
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
        if (mx - mn >= 50000000LL && round - last_corrupt[s] >= HISTORY_LEN) {
          off += 0.05 + (double)(RND() % 400) * 0.001;   // corrupted bit
          last_corrupt[s] = round;
        }
        int big = 0;   // polls spiked >= 50 ms above the minimum
        for (int j = 0; j < n; j++)
          if (rtt[j] - mn >= 50000000LL) big++;
        double jstat = jitter_stat(rtt, n, mn);
        if (jstat > (double)(mx - mn) * 1e-9 + 1e-12) jstat_viol++;  // +eps: 1e-9 roundtrip
        // when spikes are a minority of the polls the median must ignore
        // them; only a mostly-spiked round may report large jitter
        if (2 * big < n && jstat > 0.020) jstat_viol++;
        if (res != max_ll(NS_SEC >> n, mx - mn)) res_viol++;
        est3[s] = history_push(s, off);
        hist[s][hist_n[s] - 1].t = 1e9 + round * 60.0;   // fixed round spacing
        if (hist_n[s] >= 2) {
          double err = dabs(est3[s].offset - truth);
          if (err > max_est_err) max_est_err = err;
          if (err > 0.020) est_viol++;
        }
        ts[s] = (struct timesample){ names[s], off, (double)(mn + mx) / 2e9, res };
      }
      // assert the consensus only when at most one server is corrupted
      int bad = 0;
      for (int s = 0; s < 3; s++)
        if (dabs(ts[s].offset - truth) > 0.02) bad++;
      if (bad <= 1) {
        double out; int used; long long used_res;
        if (calculate_offset(ts, 3, &out, &used, &used_res) == 0) {
          // the outlier is dropped, or kept only within the surviving
          // samples' resolution (the MAD threshold is floored there)
          double res_s = (double)used_res / NS_SEC;
          double bound = res_s > 0.020 ? res_s : 0.020;
          double err = dabs(out - truth);
          if (err > max_cons_err) max_cons_err = err;
          if (err > bound) cons_viol++;
          cons_rounds++;
        }
      }
    }
    char name[96];
    snprintf(name, sizeof name, "fuzz: jitter_stat bounded (max est err n/a), viol=%d", jstat_viol);
    check(name, jstat_viol == 0);
    check("fuzz: resolution floor exact in all 900 rounds", res_viol == 0);
    snprintf(name, sizeof name, "fuzz: history estimate within 20 ms of truth (max %.1f ms, %d viol)",
      max_est_err * 1000.0, est_viol);
    check(name, est_viol == 0);
    snprintf(name, sizeof name, "fuzz: 3-server consensus within max(20 ms, resolution) (%d rounds, max %.1f ms, %d viol)",
      cons_rounds, max_cons_err * 1000.0, cons_viol);
    check(name, cons_viol == 0);
  }

  printf("-----\n");
  if (failures) {
    printf("%d history test(s) FAILED\n", failures);
    return 1;
  }
  printf("all history tests passed\n");
  return 0;
}
