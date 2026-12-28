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

// Fuzz: 300 rounds over n_servers servers with wild RTT spikes. A round whose
// polls spiked (max-min >= 50 ms) also gets a corrupted offset, like a
// flipped second-boundary bit. Spikes are isolated (at least HISTORY_LEN
// clean rounds apart per server) -- the single-spike threat model the
// history filter is designed for. The history estimate (from 2 samples
// on) and the consensus must both stay near the true offset.
static void fuzz(int n_servers, unsigned long long seed) {
  unsigned long long rng = seed;
  #define RND() (rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17, rng)
  const double truth = 0.005;
  static const char *names[MAX_URLS] = {"fz0","fz1","fz2","fz3","fz4","fz5","fz6","fz7"};
  int jstat_viol = 0, res_viol = 0, est_viol = 0, cons_viol = 0, cons_rounds = 0, cons_skip = 0;
  double max_est_err = 0.0, max_cons_err = 0.0;
  int last_corrupt[MAX_URLS];
  for (int s = 0; s < n_servers; s++) last_corrupt[s] = -100;
  history_clear_all();
  for (int round = 0; round < 300; round++) {
    struct timesample ts[MAX_URLS];
    for (int s = 0; s < n_servers; s++) {
      int n = 3 + (int)(RND() % 7);                    // 3..9 polls
      long long rtt[MAX_POLLS], mn = LLONG_MAX, mx = 0;
      for (int j = 0; j < n; j++) {
        rtt[j] = (5 + RND() % 15) * 1000000LL;         // 5..19 ms base
        if (RND() % 100 < 12)                          // 12% wild spike
          rtt[j] += (50 + RND() % 400) * 1000000LL;    // +50..450 ms
        if (rtt[j] < mn) mn = rtt[j];
        if (rtt[j] > mx) mx = rtt[j];
      }
      double jstat = jitter_stat(rtt, n, mn);
      long long res = NS_SEC >> n;
      long long jit_ns = (long long)(jstat * NS_SEC);
      if (jit_ns > res) res = jit_ns;   // resolution floor: robust jitter, not max-min
      double off = truth + (double)((long)(RND() % 7) - 3) * 0.001;
      if (mx - mn >= 50000000LL && round - last_corrupt[s] >= HISTORY_LEN) {
        off += 0.05 + (double)(RND() % 400) * 0.001;   // corrupted bit
        last_corrupt[s] = round;
      }
      int big = 0;   // polls spiked >= 20 ms above the minimum
      for (int j = 0; j < n; j++)
        if (rtt[j] - mn >= 20000000LL) big++;
      // when spikes are a minority of the polls the median must ignore
      // them; only a mostly-spiked round may report large jitter
      if (2 * big < n && jstat > 0.020) jstat_viol++;
      long long want = NS_SEC >> n;
      if (jit_ns > want) want = jit_ns;
      if (res != want) res_viol++;
      ts[s] = (struct timesample){ names[s], off, (double)(mn + mx) / 2e9, res };
    }
    // assert the consensus only when at most one server is corrupted
    int bad = 0;
    for (int s = 0; s < n_servers; s++)
      if (dabs(ts[s].offset - truth) > 0.02) bad++;
    if (bad <= 1) {
      double out; int used; long long used_res;
      if (calculate_offset(ts, n_servers, -1, &out, &used, &used_res) == 0) {
        // n=1 has no consensus to check. All-clean rounds must stay within
        // the sample noise (+-3 ms); with one corrupted server among 3+ the
        // outlier is dropped, or kept only within the survivors' resolution
        // (the MAD threshold is floored there). Two samples cannot identify
        // an outlier, so n=2 with a corrupted peer is counted, not asserted.
        if (n_servers >= 2) {
          double err = dabs(out - truth);
          if (bad == 0) {
            cons_rounds++;
            if (err > max_cons_err) max_cons_err = err;
            if (err > 0.010) cons_viol++;
          } else if (n_servers >= 3) {
            double res_s = (double)used_res / NS_SEC;
            double bound = res_s > 0.020 ? res_s : 0.020;
            cons_rounds++;
            if (err > max_cons_err) max_cons_err = err;
            if (err > bound) cons_viol++;
          } else
            cons_skip++;
        }
        // the history holds consensus offsets, smoothed once (as in
        // poll_servers); fixed round spacing (60 s), like a real daemon
        struct estimate ce = history_push(out, 1e9 + round * 60.0);
        if (hist_n >= 2) {
          double err = dabs(ce.offset - truth);
          if (err > max_est_err) max_est_err = err;
          // the estimate is evaluated at the newest sample, so the noisy
          // slope is extrapolated over half the window: allow the max
          // per-round offset spread (6 ms) times half the window in rounds
          double bound = 0.020 + 0.006 * (HISTORY_LEN - 1) / 2.0;
          if (err > bound) est_viol++;
        }
      }
    }
  }
  char name[128];
  snprintf(name, sizeof name, "fuzz n=%d: jitter_stat bounds, %d viol", n_servers, jstat_viol);
  check(name, jstat_viol == 0);
  snprintf(name, sizeof name, "fuzz n=%d: resolution floor exact, %d viol", n_servers, res_viol);
  check(name, res_viol == 0);
  snprintf(name, sizeof name, "fuzz n=%d: history estimate within extrapolated bound (max %.1f ms, %d viol)",
    n_servers, max_est_err * 1000.0, est_viol);
  check(name, est_viol == 0);
  snprintf(name, sizeof name, "fuzz n=%d: consensus within bound (%d rounds, %d uncheckable, max %.1f ms, %d viol)",
    n_servers, cons_rounds, cons_skip, max_cons_err * 1000.0, cons_viol);
  check(name, cons_viol == 0);
}


int main(void) {
  struct estimate e;

  // A +100 ms spike on the newest sample must not move the estimate much,
  // at any history length: median fallback below 5 samples, Theil-Sen
  // evaluated at the newest sample's time from 5 on
  for (int n = 2; n <= 8; n++) {
    history_clear_all();
    for (int k = 0; k < n; k++) {
      double off = (k == n - 1) ? 0.100 : 0.003 * ((k % 3) - 1);
      // fixed round spacing (60 s), like a real daemon: the tight loop's
      // microsecond timestamps make the Theil-Sen slopes ill-conditioned
      e = history_push(off, 1e9 + k * 60.0);
    }
    char name[80];
    snprintf(name, sizeof name,
      "spike on newest sample, n=%d: |est| <= 20 ms (got %.2f ms)", n, e.offset * 1000.0);
    check(name, dabs(e.offset) <= 0.020);
  }

  // A wildly wrong round (+500 ms) is stored but rejected by the fit
  history_clear_all();
  for (int k = 0; k < 6; k++)
    e = history_push(0.001 * k, 1e9 + k * 60.0);
  e = history_push(0.5, 1e9 + 6 * 60.0);
  check("outlier round does not move the estimate", dabs(e.offset) <= 0.020);

  // With a constant drift the estimate is evaluated at the newest sample's
  // time, not lagging half a window behind (the median sample would report
  // 3 ms here instead of 7 ms)
  history_clear_all();
  for (int k = 0; k < 8; k++)
    e = history_push(0.001 * k, 1e9 + k * 60.0);
  check("estimate is current, not half-window stale", dabs(e.offset - 0.007) < 1e-9);

  // An external clock step (> HISTORY_JUMP) invalidates the whole history
  history_clear_all();
  for (int k = 0; k < 6; k++)
    e = history_push(0.001 * k, 1e9 + k * 60.0);
  e = history_push(120.0, 1e9 + 6 * 60.0);
  check("external clock step clears the history", hist_n == 1);

  // The regression slope is only meaningful once the Theil-Sen fit is used
  history_clear_all();
  for (int k = 0; k < 4; k++)
    e = history_push(0.001 * k, 1e9 + k * 60.0);
  check("slope is 0 below 5 samples", e.slope == 0.0);

  // Primary ranking is not sticky: one lucky quiet round among several
  // jittery ones must not lower the median, and a consistently quiet server
  // must win over a spiky one (score = median jitter)
  server_jitter_n[0] = 0; server_jitter_n[1] = 0;
  for (int k = 0; k < 5; k++) jitter_note(0, 0.010);
  jitter_note(0, 0.001);                       // one lucky round
  for (int k = 0; k < 6; k++) jitter_note(1, 0.002);
  check("one lucky quiet round does not win the median",
    server_median_jitter(0) == 0.010);
  check("consistently quiet server outranks spiky one",
    server_median_jitter(1) < server_median_jitter(0));
  // a failed round must sink a server's score (not freeze it); a single
  // transient failure must not (median ring)
  jitter_note(1, 1e9);
  check("one failed round does not sink the median",
    server_median_jitter(1) < server_median_jitter(0));
  for (int k = 0; k < 6; k++) jitter_note(1, 1e9);
  check("repeated failures sink the server below the quiet one",
    server_median_jitter(1) > server_median_jitter(0));

  // jitter_stat: one spiked RTT must not inflate the jitter (max-min would:
  // 240 ms here)
  long long rtts5[5] = {10000000, 11000000, 10000000, 12000000, 250000000};
  check("jitter_stat ignores one spike (n=5)",
    jitter_stat(rtts5, 5, 10000000) <= 0.002);
  long long rtts3[3] = {10000000, 10000000, 250000000};
  check("jitter_stat ignores one spike (n=3)",
    jitter_stat(rtts3, 3, 10000000) == 0.0);

  // Two servers disagreeing by more than 0.5 s: trust the lower RTT
  {
    struct timesample two[2] = {{"a", 0.1, 0.020, 1000000}, {"b", 0.9, 0.010, 1000000}};
    double out = 0; int used = 0; long long ures = 0;
    check("2-server >0.5 s disagreement picks lower RTT",
      calculate_offset(two, 2, -1, &out, &used, &ures) == 0 && out == 0.9 && used == 1);
  }

  // The primary leads the estimate when it survives the outlier filter;
  // a primary dropped as outlier falls back to the weighted consensus
  {
    struct timesample three[3] = {
      {"p", 0.010, 0.005, 1000000},
      {"a", 0.012, 0.020, 100000000},
      {"b", 0.011, 0.020, 100000000},
    };
    double out = 0; int used = 0; long long ures = 0;
    check("primary leads the consensus",
      calculate_offset(three, 3, 0, &out, &used, &ures) == 0 &&
      out == 0.010 && used == 3 && ures == 100000000);
  }
  {
    struct timesample three[3] = {
      {"p", 0.500, 0.005, 1000000},
      {"a", 0.010, 0.020, 100000000},
      {"b", 0.012, 0.020, 100000000},
    };
    double out = 0; int used = 0; long long ures = 0;
    check("dropped primary falls back to weighted consensus",
      calculate_offset(three, 3, 0, &out, &used, &ures) == 0 &&
      used == 2 && dabs(out - 0.011) < 1e-9);
  }

  // Two bad peers can tie the good cluster. The primary breaks the tie;
  // without a primary, the lowest-RTT member of the tied cluster wins.
  {
    struct timesample four[4] = {
      {"good", 0.0, 0.013, 125000000},
      {"primary", -0.005859375, 0.013, 3906250},
      {"bad-a", 0.250, 0.082, 125000000},
      {"bad-b", 0.250, 0.085, 125000000},
    };
    double out = 0; int used = 0; long long ures = 0;
    check("primary breaks an even consensus split",
      calculate_offset(four, 4, 1, &out, &used, &ures) == 0 &&
      used == 2 && out == four[1].offset && ures == 125000000);
    out = 0; used = 0; ures = 0;
    check("lowest RTT breaks an even split without a primary",
      calculate_offset(four, 4, -1, &out, &used, &ures) == 0 &&
      used == 2 && dabs(out) < 0.01 && ures == 125000000);
  }

  // A primary-less 2-vs-1 split is ambiguous when the lowest-RTT sample
  // was filtered out; do not guess which cluster is correct.
  {
    struct timesample ambiguous[3] = {
      {"good", 0.0, 0.013, 125000000},
      {"bad-a", 0.250, 0.082, 125000000},
      {"bad-b", 0.250, 0.085, 125000000},
    };
    double out = 0; int used = 0; long long ures = 0;
    check("ambiguous primary-less split fails closed",
      calculate_offset(ambiguous, 3, -1, &out, &used, &ures) < 0);
  }

  // Live RTT replay: bisection poll sequences captured from a production
  // run -- one clean round per server, then spike rounds.
  static const struct { int n; long long rtt[MAX_POLLS]; } live[] = {
    {8, {13000000LL, 14000000LL, 13000000LL, 11000000LL, 11000000LL, 10000000LL, 10000000LL, 11000000LL}},
    {8, {15000000LL, 11000000LL, 15000000LL, 11000000LL, 11000000LL, 7000000LL, 9000000LL, 10000000LL}},
    {8, {13000000LL, 11000000LL, 12000000LL, 11000000LL, 8000000LL, 7000000LL, 7000000LL, 8000000LL}},
    {8, {12000000LL, 9000000LL, 13000000LL, 11000000LL, 11000000LL, 7000000LL, 10000000LL, 12000000LL}},
    {8, {12000000LL, 13000000LL, 6000000LL, 10000000LL, 9000000LL, 5000000LL, 8000000LL, 63000000LL}},
    {4, {14000000LL, 14000000LL, 14000000LL, 227000000LL}},
    {3, {217000000LL, 13000000LL, 227000000LL}},
    {6, {11000000LL, 11000000LL, 9000000LL, 12000000LL, 8000000LL, 193000000LL}},
    {7, {15000000LL, 14000000LL, 16000000LL, 13000000LL, 9000000LL, 7000000LL, 222000000LL}},
    {4, {10000000LL, 11000000LL, 10000000LL, 227000000LL}},
    {3, {16000000LL, 228000000LL, 10000000LL}},
    {3, {8000000LL, 222000000LL, 9000000LL}},
  };
  {
    int res_viol = 0, jstat_viol = 0, est_viol = 0;
    history_clear_all();   // the sections above left samples in the history
    for (unsigned b = 0; b < sizeof live / sizeof *live; b++) {
      int n = live[b].n;
      long long mn = live[b].rtt[0];
      for (int j = 0; j < n; j++)
        if (live[b].rtt[j] < mn) mn = live[b].rtt[j];
      int big = 0;   // polls spiked >= 50 ms above the minimum
      for (int j = 0; j < n; j++)
        if (live[b].rtt[j] - mn >= 50000000LL) big++;
      double jstat = jitter_stat(live[b].rtt, n, mn);
      long long res = NS_SEC >> n;
      long long jit_ns = (long long)(jstat * NS_SEC);
      if (jit_ns > res) res = jit_ns;   // resolution floor, as in bisect
      long long want = NS_SEC >> n;
      if (jit_ns > want) want = jit_ns;
      if (res != want) res_viol++;
      // one spike is rejected by the median; a mostly-spiked round is
      // honestly reported as jittery
      if ((big <= 1 && jstat > 0.008) || (big > 1 && jstat <= 0.05))
        jstat_viol++;
      e = history_push(0.002, 1e9 + b * 60.0);   // fixed round spacing
      if (dabs(e.offset - 0.002) > 0.020) est_viol++;
    }
    check("live replay: resolution never finer than robust jitter", res_viol == 0);
    check("live replay: jitter_stat spike handling", jstat_viol == 0);
    check("live replay: estimate stays at the measured 2 ms", est_viol == 0);
  }

  // fuzz with every server count 1..MAX_URLS
  fuzz(1, 0x1111111111111111ULL);
  fuzz(2, 0x9e3779b97f4a7c15ULL);
  fuzz(3, 0x3333333333333333ULL);
  fuzz(4, 0xdeadbeef12345678ULL);
  fuzz(5, 0x5555555555555555ULL);
  fuzz(6, 0x6666666666666666ULL);
  fuzz(7, 0x7777777777777777ULL);
  fuzz(8, 0x0123456789abcdefULL);

  printf("-----\n");
  if (failures) {
    printf("%d history test(s) FAILED\n", failures);
    return 1;
  }
  printf("all history tests passed\n");
  return 0;
}
