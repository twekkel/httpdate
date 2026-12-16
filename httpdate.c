#define _DEFAULT_SOURCE

#include <curl/curl.h>
#if LIBCURL_VERSION_NUM < 0x073d00
#error "httpdate needs libcurl 7.61.0 or newer"
#endif
#include "log.h"
#include "utils.h"
#ifdef WITH_NTP
#include "ntpd.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/wait.h>
#include <syslog.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>


#if defined __NetBSD__ || defined __FreeBSD__
#define adjtimex ntp_adjtime
#endif

#define DEFAULT_MAX_SLEEP       14              // 2^14  ~4.5 hours
#define DEFAULT_MIN_SLEEP       10              // 2^10  ~17 minutes
#define DEFAULT_PRECISION       3               // 3  +/- 125 ms
#define DRIFT_TAU               14400.0         // 4-hour smoothing
#define DRIFT_TO_FREQ           (1e6 * 65536.0)
#define MAX_DRIFT               32768000L       // 500 PPM
#define STEP_THRESHOLD          1.0             // Offsets > threshold: stepped
#define MAX_OFFSET              1000L
#define MAX_PPM                 2
#define MAX_URLS                8
#define NS_SEC                  1000000000L
#define VERSION                 "1.1.0"

// Prometheus metrics (-M) are a build-time feature, like the NTP server
#ifdef WITH_METRICS
#define OPTSTR_METRICS "M:"
#define USAGE_METRICS  " [-M dir]"
#else
#define OPTSTR_METRICS ""
#define USAGE_METRICS  ""
#endif

enum sync_mode {
  SYNC_MODE_NONE,
  SYNC_MODE_SET,
  SYNC_MODE_ADJUST,
  SYNC_MODE_DRIFT
};
static enum sync_mode sync_mode = SYNC_MODE_NONE;

static bool background   = false;
static bool cert_mode    = true;
static bool daemon_mode  = false;   // -D or -F
static bool ntp_server   = false;
static bool sanity_mode  = true;
static const char *proxy = NULL;
static const char *metrics_dir = NULL;   // -M: Prometheus metrics directory
static int verbose       = 0;
static long ip_resolve   = CURL_IPRESOLVE_WHATEVER;
static double server_jitter[MAX_URLS];     // last RTT spread per URL; <0 = failed
static double server_minjitter[MAX_URLS];  // min jitter seen across rounds; <0 = unknown

#define HISTORY_LEN 8
// Rounds of history before the Theil-Sen fit is trusted: below this the
// estimate is the median of raw offsets. Tune here.
#define HISTORY_MIN_TS 5

// Per-server sample history: the offset estimate is a robust regression over
// the ring, so one spike-corrupted round does not move it
struct sample { double t, offset; long long res; };
static struct sample hist[MAX_URLS][HISTORY_LEN];
static int hist_n[MAX_URLS];

// Drift estimate from the primary's regression slope (valid with enough samples)
static double drift_slope = 0.0;
static bool drift_slope_valid = false;

// A clock step invalidates all stored offsets: they were measured against
// the old clock. Slews are gradual: shift the stored samples by what was
// applied instead (done in update_clock).
static void history_clear_all(void) {
  memset(hist_n, 0, sizeof hist_n);
  drift_slope_valid = false;
}

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / NS_SEC;
}

// Estimate from server i's history: the median of the raw offsets while the
// history is short (a Theil-Sen fit needs enough samples to reject a spike),
// then the Theil-Sen median-slope fit evaluated at the median sample time,
// not the newest sample, so a spike on the newest round has no leverage.
// *est_slope is the offset change per second (the clock's fractional
// frequency); it is only meaningful once the Theil-Sen fit is used.
static void history_estimate(int i, double *est_offset, double *est_slope) {
  struct sample *h = hist[i];
  int n = hist_n[i];

  double offs[HISTORY_LEN];
  for (int j = 0; j < n; j++)
    offs[j] = h[j].offset;
  insert_sort(offs, n);

  if (n < HISTORY_MIN_TS) {
    // Lower median: with a spike on the newest sample the spike is the max
    *est_offset = offs[(n - 1) / 2];
    *est_slope = 0.0;
    return;
  }

  // Theil-Sen: median of pairwise slopes and of the intercepts, robust
  // against one spike-corrupted sample (least-squares is not)
  double slopes[HISTORY_LEN * (HISTORY_LEN - 1) / 2];
  int ns = 0;
  for (int a = 0; a < n; a++)
    for (int b = a + 1; b < n; b++) {
      double dt = h[b].t - h[a].t;
      if (dt > 0.0) slopes[ns++] = (h[b].offset - h[a].offset) / dt;
    }
  if (ns == 0) {   // all samples share a timestamp: no slope information
    *est_offset = offs[(n - 1) / 2];
    *est_slope = 0.0;
    return;
  }
  insert_sort(slopes, ns);
  double slope = slopes[ns / 2];
  double inter[HISTORY_LEN], times[HISTORY_LEN];
  for (int j = 0; j < n; j++) {
    inter[j] = h[j].offset - slope * h[j].t;
    times[j] = h[j].t;
  }
  insert_sort(inter, n);
  insert_sort(times, n);
  *est_offset = inter[n / 2] + slope * times[n / 2];
  *est_slope = slope;
}

// Record one measurement of server i and return the history-based estimate.
// A round whose resolution is much coarser than the history's median was
// degraded by jitter (the bisection exited early): it is kept out of the
// history so it cannot pull the estimate, but the caller still reports its
// resolution.
static void history_push(int i, double offset, long long res,
  double *est_offset, double *est_slope) {
  struct sample *h = hist[i];
  if (hist_n[i] > 0) {
    double res_d[HISTORY_LEN];
    for (int j = 0; j < hist_n[i]; j++)
      res_d[j] = (double)h[j].res;
    insert_sort(res_d, hist_n[i]);
    if ((double)res > 2.0 * res_d[hist_n[i] / 2]) {
      history_estimate(i, est_offset, est_slope);
      return;
    }
  }
  if (hist_n[i] == HISTORY_LEN)
    memmove(h, h + 1, (HISTORY_LEN - 1) * sizeof *h);
  else
    hist_n[i]++;
  h[hist_n[i] - 1] = (struct sample){ now_s(), offset, res };
  history_estimate(i, est_offset, est_slope);
}

// Record a jitter measurement: the last value for this round, and the
// minimum across rounds for ranking -- a server with one clean round keeps
// its good rank through later spikes
static void jitter_note(int i, double j) {
  server_jitter[i] = j;
  if (server_minjitter[i] < 0 || j < server_minjitter[i])
    server_minjitter[i] = j;
}
#ifdef WITH_NTP
static volatile sig_atomic_t ntp_pid  = -1;  // written by signal handlers
static volatile sig_atomic_t ntp_died = 0;   // set when the NTP child exits
#endif

struct timesample {
  const char *url;
  double offset;
  double rtt;
  long long resolution;
};

static inline long long min_ll(long long a, long long b) { return a < b ? a : b; }
static inline long long max_ll(long long a, long long b) { return a > b ? a : b; }
static inline double min_d(double a, double b) { return a < b ? a : b; }

static inline bool is_slew_mode(void) {
  return sync_mode == SYNC_MODE_ADJUST || sync_mode == SYNC_MODE_DRIFT;
}

static inline bool is_drift_mode(void) {
  return sync_mode == SYNC_MODE_DRIFT;
}

static size_t get_remote_time(void *contents, size_t size,
  size_t nmemb, void *userdata) {
  const char *buffer = contents;
  char *remotetime   = userdata;
  size_t len         = size * nmemb;

  if (len >= 6 + 5 + 20 && strncasecmp(buffer, "date: ", 6) == 0) {
    memcpy(remotetime, buffer + 11, 20);
    remotetime[20] = '\0';
  }

  return len;
}

static long long offset_sec(const char *remotetime, time_t local_sec) {
  const long long remote = parse_imf_fixdate(remotetime);
  return remote < 0 ? LLONG_MAX : (long long)(local_sec - remote);
}

static int set_clock(double timedelta) {
  struct timespec now, d;
  char   buffer[32] = {0};

  // Split the delta into whole seconds and nanoseconds and add it in
  // integer arithmetic: folding it into the epoch as a double loses
  // sub-microsecond precision and can round tv_nsec to exactly 1e9,
  // which clock_settime rejects with EINVAL
  d.tv_sec  = (time_t)timedelta;
  d.tv_nsec = (long)((timedelta - (double)d.tv_sec) * 1e9);
  if (d.tv_nsec < 0) { d.tv_nsec += NS_SEC; d.tv_sec--; }
  if (d.tv_nsec >= NS_SEC) { d.tv_nsec -= NS_SEC; d.tv_sec++; }

  clock_gettime(CLOCK_REALTIME, &now);
  now.tv_sec  += d.tv_sec;
  now.tv_nsec += d.tv_nsec;
  if (now.tv_nsec >= NS_SEC) { now.tv_nsec -= NS_SEC; now.tv_sec++; }
  if (now.tv_nsec < 0)          { now.tv_nsec += NS_SEC; now.tv_sec--; }

  int ret = clock_settime(CLOCK_REALTIME, &now);

  if (ret) {
    print_log(1, "error setting time: %s", strerror(errno));
    return ret;
  }

  // Log the new time only after the clock change succeeded
  struct tm *tm = gmtime(&now.tv_sec);
  if (tm) {
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S GMT", tm);
    print_log(0, "Set time: %s", buffer);
  }

  return ret;
}

static int adjust_clock(double timedelta) {
  struct timeval    timeofday;

  print_log(0, "Adjusting %lld ms", to_ms(timedelta));

  timeofday.tv_sec  = (time_t)timedelta;
  timeofday.tv_usec = (long)((timedelta - (double)timeofday.tv_sec) * 1e6L);
  if (timeofday.tv_usec < 0) {
    timeofday.tv_usec += 1000000L;
    timeofday.tv_sec--;
  }

  return adjtime(&timeofday, NULL);
}

// Mark the clock synchronized (status 0 clears STA_UNSYNC) and report the
// error estimate: all arguments in seconds
static int set_status(double offset, double resolution, double rtt) {
  struct timex txc = {0};

  txc.modes = MOD_STATUS | MOD_ESTERROR | MOD_MAXERROR;
  txc.esterror = (long)(resolution / 2 * 1e6);
  txc.maxerror = (long)((dabs(offset) + resolution / 2 + rtt / 2) * 1e6);
  if (verbose)
    print_log(0, "Set clock synchronized");

  return adjtimex(&txc);
}

static double clampd(double v, double lo, double hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static int adjust_freq(double drift, double confidence) {
  struct timex tmx = {0};

  if (adjtimex(&tmx) < 0) {
    print_log(1, "adjtimex read failed: %s", strerror(errno));
    return -1;
  }

  double target = DRIFT_TO_FREQ * drift * confidence;
  if (target != target) {  // NaN
    print_log(1, "invalid drift/confidence, skipping");
    return -1;
  }

  double max_delta = (double)MAX_PPM * 65536.0;
  long delta = (long)clampd(target, -max_delta, max_delta);
  tmx.freq = (long)clampd((double)(tmx.freq + delta), -MAX_DRIFT, MAX_DRIFT);
  tmx.modes = MOD_FREQUENCY;

  if (adjtimex(&tmx) < 0) {
    print_log(1, "Frequency change failed: %s", strerror(errno));
    return -1;
  }

  print_log(0, "Set frequency %li", tmx.freq);
  return 0;
}

// The round trip time of the request: valid per transfer, also when the
// keep-alive connection is reused (connect/lookup timers would stay 0)
static long long get_rtt(CURL *curl) {
  curl_off_t t_start = 0, t_pre = 0;
  curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME_T, &t_start);
  curl_easy_getinfo(curl, CURLINFO_PRETRANSFER_TIME_T, &t_pre);
  return (long long)(t_start - t_pre) * 1000LL;
}

// One keep-alive connection to one server
struct session {
  CURL *curl;
  struct curl_slist *hdrs;
  const char *url;
  char date[21];    // "DD Mon YYYY HH:MM:SS" of the last response
};

static void session_close(struct session *s) {
  curl_slist_free_all(s->hdrs);
  curl_easy_cleanup(s->curl);
}

// Connect and issue one untimed request, so DNS, TCP and TLS setup are
// out of the way before the timed polls. *rtt_ns gets that request's RTT.
// Returns 0 on success; on failure the session is already closed.
static int session_open(struct session *s, const char *url, long long *rtt_ns) {
  *s = (struct session){ .curl = curl_easy_init(), .url = url };
  if (!s->curl) return -1;

  CURL *c = s->curl;
  s->hdrs = curl_slist_append(NULL, "Cache-Control: no-cache");

  if (proxy)
    curl_easy_setopt(c, CURLOPT_PROXY, proxy);
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, s->hdrs);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, get_remote_time);
  char *date = s->date;
  curl_easy_setopt(c, CURLOPT_HEADERDATA, date);
  curl_easy_setopt(c, CURLOPT_IPRESOLVE, ip_resolve);
  curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
  curl_easy_setopt(c, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 5L);
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "httpdate/"VERSION);
  if (!cert_mode) {
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
  }
  if (verbose > 2)
    curl_easy_setopt(c, CURLOPT_VERBOSE, 1L);

  CURLcode res = curl_easy_perform(c);
  if (res != CURLE_OK) {
    print_log(1, "failed: %s %s", url, curl_easy_strerror(res));
    session_close(s);
    return -1;
  }
  *rtt_ns = get_rtt(c);
  return 0;
}

// One request, scheduled so it reaches the server at sub-second local time
// "when". comp_ns is the latency compensation (the minimum RTT seen so far,
// so one spiked poll cannot misplace the next one); on exit *rtt_ns is the
// new RTT. Returns 0 on success and fills sec_offset, -1 on failure.
static int poll_at(struct session *s, long long when, long long comp_ns,
  long long *sec_offset, long long *rtt_ns) {
  struct timespec wake;
  long long target = (when - comp_ns / 2) % NS_SEC;
  if (target < 0) target += NS_SEC;

  // Absolute wake time: next moment the wall clock reads "target" ns
  clock_gettime(CLOCK_REALTIME, &wake);
  if (wake.tv_nsec > target) wake.tv_sec++;
  wake.tv_nsec = target;

  // Local second in which the request reaches the server
  time_t local_sec = wake.tv_sec + ((long long)wake.tv_nsec + comp_ns / 2) / NS_SEC;

  // clock_nanosleep returns the error number directly, not -1/errno
  int sleep_rc;
  while ((sleep_rc = clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &wake, NULL)) == EINTR)
    ;
  if (sleep_rc != 0) {
    print_log(1, "%s clock_nanosleep: %s", s->url, strerror(sleep_rc));
    return -1;
  }

  s->date[0] = '\0';
  CURLcode res = curl_easy_perform(s->curl);
  if (res != CURLE_OK) {
    print_log(1, "failed: %s %s", s->url, curl_easy_strerror(res));
    return -1;
  }
  *rtt_ns = get_rtt(s->curl);

  if (s->date[0] == '\0') {
    print_log(1, "%s no valid timestamp", s->url);
    return -1;
  }
  *sec_offset = offset_sec(s->date, local_sec);
  if (*sec_offset == LLONG_MAX) {
    print_log(1, "%s unknown time format", s->url);
    return -1;
  }
  return 0;
}

// Robust round jitter: median of (rtt - min) over the round's requests.
// max-min grows with the request count, which made short sanity checks look
// quieter than full bisections when ranking servers; the median does not,
// and one spiked poll cannot inflate it
static double jitter_stat(const long long rtts[], int n, long long min_ns) {
  double d[12];
  for (int j = 0; j < n; j++)
    d[j] = (double)(rtts[j] - min_ns) * 1e-9;
  insert_sort(d, n);
  return d[n / 2];
}

// Measure the offset of one server by bisecting the local second boundary.
// *tick receives the estimated sub-second time of that boundary, *resolution
// the uncertainty of the offset (never finer than the RTT jitter), *jitter
// the RTT spread of the polls. Returns 0 on success, -1 on failure.
static int bisect(const char *url, int precision, double *offset, double *rtt,
  long long *resolution, double *jitter, long long *tick) {
  struct session s;
  long long rtt_ns, min_ns, max_ns, total_ns = 0;
  long long nap = NS_SEC, when = nap >> precision;
  long long sec_offset, first_offset = 0, prev_offset = 0;
  long long rtts[12];   // warm-up + at most one RTT per poll (precision <= 9)
  int polls = 0, rn = 0;

  if (session_open(&s, url, &rtt_ns) < 0) return -1;
  min_ns = max_ns = rtt_ns;
  rtts[rn++] = rtt_ns;

  do {
    if (verbose > 1)
      print_log(0, "bisect: %i, when: %09lli", polls, when);

    if (poll_at(&s, when, min_ns, &sec_offset, &rtt_ns) < 0) {
      session_close(&s);
      return -1;
    }
    rtts[rn++] = rtt_ns;
    min_ns = min_ll(min_ns, rtt_ns);
    max_ns = max_ll(max_ns, rtt_ns);
    total_ns += rtt_ns;

    // Halve the step, keeping the direction: right-shifting a negative long
    // long is implementation-defined, so halve the magnitude and reapply
    // the sign explicitly -- dropping it would bounce the walk away from the
    // boundary after the first flip
    long long half = llabs(nap) >> 1;
    nap = nap < 0 ? -half : half;
    if (polls++ == 0)
      first_offset = sec_offset;
    else if (sec_offset != prev_offset)
      nap = -nap;
    prev_offset = sec_offset;

    if (verbose > 1)
      print_log(0, "%-25s %s (%lld ms) => %lld", url, s.date,
        rtt_ns / 1000000L, sec_offset);

    when += nap;

    // Stop if the RTT jitter exceeds the current bisection step size
    if (max_ns - min_ns > llabs(nap)) {
      if (verbose > 1)
        print_log(0, "%s RTT jitter %lld ms exceeds step size %lld ms",
          url, (max_ns - min_ns) / 1000000LL, llabs(nap) / 1000000LL);
      break;
    }
  } while (polls < precision);

  if (verbose > 1) print_log(0, "when: %lld, nap: %lld", when, nap);

  *tick   = when;
  *offset = -(double)first_offset + 1.0 - (double)when / (double)NS_SEC;
  *rtt    = (double)total_ns / polls * 1e-9;
  *jitter = jitter_stat(rtts, rn, min_ns);
  // Never report a finer resolution than the jitter
  long long res = NS_SEC >> polls;
  if (max_ns - min_ns > res) res = max_ns - min_ns;
  *resolution = res;

  session_close(&s);
  return 0;
}

// Validate a server against the primary with two bracket polls at
// tick -/+ window. The second-boundary bit must flip between them (a second
// wrap adds +1 to both local and remote, cancelling the flip), and the
// absolute bit must match the primary's whole-second offset within 1 s --
// the flip difference alone is blind to constant whole-second errors.
// Returns 0 if the server agrees (filling avg RTT and jitter), 1 if it
// answered but disagrees, -1 if it could not be measured.
static int sanity_check(const char *url, long long tick, long long window,
  double prim_offset, double *rtt, double *jitter) {
  struct session s;
  long long rtt_ns, min_ns, max_ns, total_ns = 0, bit[2], w[2];
  long long rtts[3];   // warm-up + the two bracket polls
  int rn = 0;
  int ret = -1;

  if (session_open(&s, url, &rtt_ns) < 0) return -1;
  min_ns = max_ns = rtt_ns;
  rtts[rn++] = rtt_ns;

  for (int k = 0; k < 2; k++) {
    w[k] = ((tick + (k ? window : -window)) % NS_SEC + NS_SEC) % NS_SEC;
    if (poll_at(&s, w[k], min_ns, &bit[k], &rtt_ns) < 0)
      goto done;
    rtts[rn++] = rtt_ns;
    min_ns = min_ll(min_ns, rtt_ns);
    max_ns = max_ll(max_ns, rtt_ns);
    total_ns += rtt_ns;
  }

  if (verbose > 1)
    print_log(0, "%-25s sanity: %09lli / %09lli => %lld / %lld",
      url, w[0], w[1], bit[0], bit[1]);

  // Agree iff the tick lies inside the bracket: bit steps -1 at the tick
  // and +1 at the 1 s wrap, so across the bracket agree means
  // bit[1]-bit[0] != (w[1] < w[0]). Plus the absolute whole-second check:
  // nearest integer without libm (llround needs -lm, which we don't link)
  long long expect = (long long)(prim_offset + (prim_offset >= 0 ? 0.5 : -0.5));
  if (bit[1] - bit[0] == (w[1] < w[0]) ||
      llabs(bit[0] - expect) > 1 || llabs(bit[1] - expect) > 1) {
    ret = 1;
    if (verbose)
      print_log(0, "%-25s | sanity check failed: tick outside +/- %lld ms window",
        url, to_ms((double)window / NS_SEC));
  } else {
    *rtt    = (double)total_ns / 2.0 * 1e-9;
    *jitter = jitter_stat(rtts, rn, min_ns);
    ret = 0;
  }

done:
  session_close(&s);
  return ret;
}

// *used_res gets the coarsest resolution among the samples that survived
// the outlier filter, so the reported uncertainty describes the consensus,
// not a dropped sample
static int calculate_offset(struct timesample samples[], int valid_samples,
  double *out, int *used_samples, long long *used_res) {
  // Two servers that disagree: trust the one with the lowest RTT
  if (valid_samples == 2 && dabs(samples[0].offset - samples[1].offset) > 0.5) {
    int best = samples[0].rtt < samples[1].rtt ? 0 : 1;
    *out = samples[best].offset;
    *used_samples = 1;
    *used_res = samples[best].resolution;
    return 0;
  }

  double tmp[MAX_URLS];
  for (int j = 0; j < valid_samples; j++)
    tmp[j] = samples[j].offset;

  insert_sort(tmp, valid_samples);
  double median_offset = tmp[valid_samples / 2];

  // Use Median Absolute Deviation (MAD) for outlier detection
  for (int j = 0; j < valid_samples; j++)
    tmp[j] = dabs(samples[j].offset - median_offset);

  insert_sort(tmp, valid_samples);
  double mad = tmp[valid_samples / 2];

  // Drop samples more than 3 MADs away from the median. With exactly
  // agreeing samples MAD is 0 and the threshold would drop valid samples,
  // so floor it at the median resolution (median in ns, converted once)
  double threshold = 3.0 * mad;
  long long res[MAX_URLS];
  for (int j = 0; j < valid_samples; j++)
    res[j] = samples[j].resolution;
  for (int j = 1; j < valid_samples; j++) {
    long long k = res[j];
    int i = j - 1;
    while (i >= 0 && res[i] > k) { res[i + 1] = res[i]; i--; }
    res[i + 1] = k;
  }
  double res_floor = (double)res[valid_samples / 2] / NS_SEC;
  if (threshold < res_floor) threshold = res_floor;

  double weighted_sum = 0.0;
  double total_weight = 0.0;
  int used = 0;
  long long max_used_res = 0;

  for (int j = 0; j < valid_samples; j++) {
    if (dabs(samples[j].offset - median_offset) > threshold) {
      if (verbose)
        print_log(0, "%-25s | Dropping outlier: %lld ms from median",
          samples[j].url, to_ms(samples[j].offset - median_offset));
      continue;
    }

    // Weight by inverse RTT; the 1 ms floor avoids division by zero
    double weight = 1.0 / (samples[j].rtt + 0.001);
    weighted_sum += samples[j].offset * weight;
    total_weight += weight;
    used++;
    max_used_res = max_ll(max_used_res, samples[j].resolution);
  }

  if (total_weight <= 0)
    return -1;

  *used_samples = used;
  *used_res = max_used_res;
  *out = weighted_sum / total_weight;
  return 0;
}

static void show_help(void) {
  printf("httpdate version "VERSION"\n"
#ifdef WITH_NTP
         "Usage: httpdate [-46acdDFhnsStvx] [-p #] [-P proxy]" USAGE_METRICS " <URLs> ...\n\n"
#else
         "Usage: httpdate [-46acdDFhnstvx] [-p #] [-P proxy]" USAGE_METRICS " <URLs> ...\n\n"
#endif
         "  -4    force IPv4 resolution\n"
         "  -6    force IPv6 resolution\n"
         "  -a    adjust time gradually\n"
         "  -c    disable SSL certificate check\n"
         "  -d    debug/verbose output\n"
         "  -D    run as daemon\n"
         "  -F    run daemon in foreground\n"
         "  -h    help\n"
         "  -n    ignore proxy environment variables\n"
#ifdef WITH_METRICS
         "  -M    write Prometheus metrics to this directory\n"
#endif
         "  -p    precision (1..9, default: %d)\n"
         "  -P    use proxy server (e.g., http://proxy:port or host:port)\n"
         "  -s    set time\n"
#ifdef WITH_NTP
         "  -S    run a minimal NTP server (daemon mode)\n"
#endif
         "  -t    disable time sanity check (limit: %ld s)\n"
         "  -v    show version\n"
         "  -x    adjust time and frequency to correct clock drift (daemon mode)\n",
         DEFAULT_PRECISION, MAX_OFFSET);
}

#ifdef WITH_NTP
// Stop the NTP server child, so it does not outlive this process
static void stop_ntp_server(void) {
  // Snapshot once: handle_sigchld may set ntp_pid = -1 between the check and
  // the kill, which would turn this into kill(-1, SIGTERM) -- every process
  pid_t pid = (pid_t)ntp_pid;
  if (pid > 0) {
    kill(pid, SIGTERM);
    // Wait until the child is gone, so UDP port 123 is free again
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR);
    ntp_pid = -1;
  }
}

// On SIGTERM, stop NTP server
static void handle_signal(int sig) {
  int saved_errno = errno;
  sigset_t chld;
  sigemptyset(&chld);
  sigaddset(&chld, SIGCHLD);   // keep handle_sigchld from clearing ntp_pid mid-stop
  sigprocmask(SIG_BLOCK, &chld, NULL);
  stop_ntp_server();
  errno = saved_errno;
  signal(sig, SIG_DFL);
  raise(sig);
}

// Flag the NTP child's exit and main loop logs it
static void handle_sigchld(int sig) {
  (void)sig;
  int saved_errno = errno;
  while (waitpid(-1, NULL, WNOHANG) > 0);
  ntp_pid = -1;
  ntp_died = 1;
  errno = saved_errno;
}
#endif

// Read one byte from fd (retry on EINTR), then close it. Returns 1 on success.
static int read_byte(int fd, char *c) {
  ssize_t n;
  do {
    n = read(fd, c, 1);
  } while (n < 0 && errno == EINTR);
  close(fd);
  return n == 1;
}

#ifdef WITH_NTP
// Fork the NTP server, wait until it listens, and install the signal handlers.
// Returns 0 on success, -1 on failure.
static int start_ntp_server(void) {
  int ready[2];
  if (pipe(ready) < 0) {
    print_log(1, "Failed to create pipe for NTP server: %s", strerror(errno));
    return -1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    print_log(1, "Failed to fork for NTP server: %s", strerror(errno));
    close(ready[0]);
    close(ready[1]);
    return -1;
  }
  if (pid == 0) {
    close(ready[0]);
    _exit(run_ntp_server(ready[1], metrics_dir));
  }

  close(ready[1]);
  char c;
  if (!read_byte(ready[0], &c)) {
    print_log(1, "NTP server failed to start");
    return -1;
  }
  ntp_pid = pid;

  // Stop the NTP server on termination, and reap it when it exits first
  struct sigaction sa = {0};
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = handle_signal;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  sa.sa_handler = handle_sigchld;
  sigaction(SIGCHLD, &sa, NULL);

  return 0;
}
#endif

// Child reports startup status through this fd; the parent exits 0 or 1.
static int confirm_fd = -1;

// Detach from the terminal. The parent waits for startup, including the NTP
// bind, so "httpdate -D" returns the actual startup result.
static void daemonize(void) {
  int startup[2];
  if (pipe(startup) < 0) {
    print_log(1, "Failed to create pipe for daemon startup: %s", strerror(errno));
    exit(1);
  }

  pid_t pid = fork();
  if (pid < 0) {
    print_log(1, "Failed to fork for daemon: %s", strerror(errno));
    exit(1);
  }
  if (pid > 0) {
    close(startup[1]);
    char c = '0';
    if (!read_byte(startup[0], &c) || c != '1') {
      print_log(1, "Daemon startup failed");
      exit(1);
    }
    _exit(0);
  }

  close(startup[0]);
  if (setsid() < 0 || chdir("/") < 0) {
    print_log(1, "Daemon initialization failed: %s", strerror(errno));
    close(startup[1]);
    exit(1);
  }

  int fd = open("/dev/null", O_RDWR);
  if (fd < 0) {
    print_log(1, "Failed to open /dev/null: %s", strerror(errno));
    close(startup[1]);
    exit(1);
  }
  dup2(fd, STDIN_FILENO);
  dup2(fd, STDOUT_FILENO);
  dup2(fd, STDERR_FILENO);
  if (fd > STDERR_FILENO)
    close(fd);

  confirm_fd = startup[1];
}

// Returns the next sleep interval (a power of two exponent), or -1 on failure
static int update_clock(double avgtime, long long resolution, double rtt, int interval) {
  static time_t starttime = 0;

  if (verbose || !daemon_mode)
    print_log(0, "Offset: %lld ms", to_ms(avgtime));

  double threshold = (double)resolution / NS_SEC;

  // Consider +/- .5s a valid sync state
  if (is_drift_mode() && dabs(avgtime) < 0.5) {
    if (set_status(avgtime, threshold, rtt) < 0)
      print_log(1, "adjtimex status failed: %s", strerror(errno));
  }

  // Increase interval when avgtime is within measurement uncertainty
  if (dabs(avgtime) <= threshold) {
    if (verbose || !daemon_mode)   // same visibility as the "Offset:" line above
      print_log(0, "Offset %lld ms within resolution %lld ms, no adjustment",
        to_ms(avgtime), to_ms((double)resolution / NS_SEC));
    return interval < DEFAULT_MAX_SLEEP ? interval + 1 : interval;
  }

  // Avoid bouncing between upper/lower limit when (almost) in sync
  if (dabs(avgtime) < 1.0 && sync_mode != SYNC_MODE_SET) avgtime /= 2;

  // Too large to slew (adjtime is ~0.5 ms/s): step instead of slewing
  if (is_slew_mode() && dabs(avgtime) > STEP_THRESHOLD) {
    int ret = set_clock(avgtime);
    if (ret == 0) {
      history_clear_all();   // stored offsets were measured against the old clock
      sanity_mode = true;
    }
    starttime = 0;
    return ret < 0 ? -1 : DEFAULT_MIN_SLEEP;
  }

  if (sync_mode == SYNC_MODE_SET && set_clock(avgtime) < 0)
    return -1;
  if (sync_mode == SYNC_MODE_SET)
    history_clear_all();
  if (is_slew_mode()) {
    if (adjust_clock(avgtime) < 0) {
      print_log(1, "adjtime failed: %s", strerror(errno));
      return -1;
    }
    // The slew removes avgtime of offset: shift the stored samples so the
    // regression is not biased toward pre-slew values while it decays
    for (int i = 0; i < MAX_URLS; i++)
      for (int j = 0; j < hist_n[i]; j++)
        hist[i][j].offset -= avgtime;
  }

  if (daemon_mode && is_drift_mode()) {
    if (starttime) {
      // Calculate systematic clock drift: prefer the regression slope over
      // the primary's sample history (raw offsets, so unaffected by the /2
      // damping above); fall back to offset/elapsed with a single sample
      double elapsed = (double)(time(NULL) - starttime);
      double drift = drift_slope_valid ? drift_slope : avgtime / elapsed;
      print_log(0, "Drift %.2f PPM, %.2f s/day", drift * 1e6, drift * 86400);

      // Adjust the clock frequency, weighted by elapsed time
      if (adjust_freq(drift, elapsed / (elapsed + DRIFT_TAU)) < 0)
        print_log(1, "Frequency change failed");
    }
    starttime = time(NULL);
  }

  // DEFAULT_MIN_SLEEP for large corrections, otherwise ease back off
  if (dabs(avgtime) > (threshold * 2.0))
    return DEFAULT_MIN_SLEEP;
  return interval > DEFAULT_MIN_SLEEP ? interval - 1 : interval;
}

#ifdef WITH_METRICS
// Expose the last poll result as httpdate.prom. A poll without any usable
// server (valid_servers 0) reports NaN, never the previous poll's values
static void write_httpdate_metrics(double offset, long long resolution,
  double rtt, int valid_servers) {
  char offset_s[24], resolution_s[24], rtt_s[24];
  if (valid_servers > 0) {
    snprintf(offset_s, sizeof(offset_s), "%.9f", offset);
    snprintf(resolution_s, sizeof(resolution_s), "%.9f", (double)resolution / NS_SEC);
    snprintf(rtt_s, sizeof(rtt_s), "%.9f", rtt);
  } else {
    strcpy(offset_s, "NaN");
    strcpy(resolution_s, "NaN");
    strcpy(rtt_s, "NaN");
  }
  write_metrics_file(metrics_dir, "httpdate.prom",
    "# HELP httpdate_offset_seconds Last measured clock offset (positive: local clock ahead; NaN if the last poll failed).\n"
    "# TYPE httpdate_offset_seconds gauge\n"
    "httpdate_offset_seconds %s\n"
    "# HELP httpdate_resolution_seconds Uncertainty of the last measurement (NaN if the last poll failed).\n"
    "# TYPE httpdate_resolution_seconds gauge\n"
    "httpdate_resolution_seconds %s\n"
    "# HELP httpdate_rtt_seconds Round trip time of the fastest server (NaN if the last poll failed).\n"
    "# TYPE httpdate_rtt_seconds gauge\n"
    "httpdate_rtt_seconds %s\n"
    "# HELP httpdate_servers_valid Servers that passed all filters (0 if the last poll failed).\n"
    "# TYPE httpdate_servers_valid gauge\n"
    "httpdate_servers_valid %d\n",
    offset_s, resolution_s, rtt_s, valid_servers);
}
#endif

// Parse the command line into the globals. Returns the precision.
static int parse_args(int argc, char *argv[]) {
  int         precision     = DEFAULT_PRECISION;
  int         precision_set = 0;
  const char *proxy_arg     = NULL;
  bool        no_proxy      = false;
  int         param;

  // Bitmask of the options to reject impossible combinations after parsing
  enum {
    OPT_IPV4       = 1 << 0,
    OPT_IPV6       = 1 << 1,
    OPT_ADJUST     = 1 << 2,
    OPT_SET        = 1 << 3,
    OPT_DRIFT      = 1 << 4,
    OPT_NTP        = 1 << 5,
    OPT_DAEMON     = 1 << 6,
    OPT_FOREGROUND = 1 << 7
  };
  int seen = 0;

  while ((param = getopt(argc, argv, "46acdDFhn" OPTSTR_METRICS "p:P:sStvx")) != -1)
    switch(param) {
      case '4':
        seen |= OPT_IPV4;
        ip_resolve = CURL_IPRESOLVE_V4;
        break;
      case '6':
        seen |= OPT_IPV6;
        ip_resolve = CURL_IPRESOLVE_V6;
        break;
      case 'a':
        seen |= OPT_ADJUST;
        sync_mode = SYNC_MODE_ADJUST;
        break;
      case 'c':
        cert_mode = false;
        break;
      case 'd':
        if (verbose < 3) verbose++;
        break;
      case 'D':
        seen |= OPT_DAEMON;
        daemon_mode = true;
        background = true;
        set_log_dest(LOG_DEST_SYSLOG);
        if (!is_drift_mode()) sync_mode = SYNC_MODE_ADJUST;
        break;
      case 'F':
        seen |= OPT_FOREGROUND;
        daemon_mode = true;
        set_log_dest(LOG_DEST_CONSOLE);
        if (!is_drift_mode()) sync_mode = SYNC_MODE_ADJUST;
        break;
      case 'h':
        show_help();
        exit(0);
      case 'n':
        no_proxy = true;
        break;
      case 'M':
        metrics_dir = optarg;
        break;
      case 'p': {
        char *endptr;
        precision = (int)strtol(optarg, &endptr, 10);
        if (endptr == optarg || *endptr != '\0' ||
            precision < 1 || precision > 9) {
          fprintf(stderr, "Error: precision must be between 1 and 9\n");
          exit(1);
        }
        precision_set = 1;
        break;
      }
      case 'P':
        proxy_arg = optarg;
        break;
      case 's':
        seen |= OPT_SET;
        sync_mode = SYNC_MODE_SET;
        break;
      case 'S':
        seen |= OPT_NTP;
        ntp_server = true;
        sync_mode  = SYNC_MODE_DRIFT;
        break;
      case 't':
        sanity_mode = false;
        break;
      case 'v':
        printf("httpdate version %s\n", VERSION);
        exit(0);
      case 'x':
        seen |= OPT_DRIFT;
        sync_mode = SYNC_MODE_DRIFT;
        break;
      case '?':
      default:
        show_help();
        exit(1);
    }

  if ((seen & (OPT_IPV4 | OPT_IPV6)) == (OPT_IPV4 | OPT_IPV6)) {
    fprintf(stderr, "Error: -4 and -6 are mutually exclusive\n");
    exit(1);
  }
  if ((seen & (OPT_DAEMON | OPT_FOREGROUND)) == (OPT_DAEMON | OPT_FOREGROUND)) {
    fprintf(stderr, "Error: -D and -F are mutually exclusive\n");
    exit(1);
  }
  if (__builtin_popcount(seen & (OPT_ADJUST | OPT_SET | OPT_DRIFT | OPT_NTP)) > 1) {
    fprintf(stderr, "Error: -a, -s, -x and -S are mutually exclusive\n");
    exit(1);
  }
  if ((seen & OPT_SET) && (seen & (OPT_DAEMON | OPT_FOREGROUND))) {
    fprintf(stderr, "Error: -s is not valid in daemon mode (-D or -F)\n");
    exit(1);
  }

  // -x uses maximum precision unless -p is explicitly specified.
  if (is_drift_mode() && !precision_set)
    precision = 9;
  // -P overrides -n; otherwise use proxy environment variables.
  proxy = proxy_arg ? proxy_arg : (no_proxy ? "" : NULL);

  if (argv[optind] == NULL) {
    show_help();
    exit(1);
  }

#ifndef WITH_NTP
  if (ntp_server) {
    fprintf(stderr, "Error: NTP server support not compiled in (build with: make WITH_NTP=1)\n");
    exit(1);
  }
#endif

  if (ntp_server && !daemon_mode) {
    fprintf(stderr, "Error: -S is only valid in daemon mode (-D or -F)\n");
    exit(1);
  }

#ifndef WITH_METRICS
  if (metrics_dir) {
    fprintf(stderr, "Error: metrics support not compiled in (build with: make WITH_METRICS=1)\n");
    exit(1);
  }
#endif

  if (argc - optind > MAX_URLS) {
    print_log(1, "Too many URLs specified");
    exit(1);
  }

  return precision;
}

// Daemonize or log the start, depending on the run mode
static void start_run_mode(void) {
  if (background) {
    openlog("httpdate", LOG_PID, LOG_DAEMON);
    daemonize();
  }
  if (daemon_mode)
    print_log(0, "httpdate version "VERSION" started");
}

// The -D parent is still waiting: confirm that startup succeeded
static void confirm_startup(void) {
  if (confirm_fd < 0) return;
  if (write(confirm_fd, "1", 1) < 0)
    print_log(1, "write confirm byte: %s", strerror(errno));
  close(confirm_fd);
  confirm_fd = -1;
}

// The primary is unconfirmed (nobody agrees with it, or its own jitter
// degraded the resolution): bisect the other servers too and combine all
// independent offsets with the median/MAD consensus. The primary's
// measurement is reused, not repeated.
// Full bisection of one server into a timesample, applying the MAX_OFFSET
// sanity limit. Returns 0 on success (and the RTT jitter), -1 on failure.
static int measure(const char *url, int precision, struct timesample *s,
  double *jitter, long long *tick) {
  if (bisect(url, precision, &s->offset, &s->rtt, &s->resolution, jitter, tick) < 0)
    return -1;
  if (sanity_mode && dabs(s->offset) > MAX_OFFSET) {
    if (verbose)
      print_log(0, "%-25s | Offset exceeds %ld s, ignored", url, MAX_OFFSET);
    return -1;
  }
  s->url = url;
  return 0;
}

static void consensus_fallback(char **urls, int n_urls, int precision, int best,
  double *avgtime, long long *resolution, double *min_rtt, int *valid_servers) {
  struct timesample samples[MAX_URLS];
  int n = 0;

  samples[n++] = (struct timesample){ urls[best], *avgtime, *min_rtt, *resolution };

  for (int i = 0; i < n_urls; i++) {
    struct timesample ts;
    double j;
    long long tick;
    if (i == best || measure(urls[i], precision, &ts, &j, &tick) < 0)
      continue;
    jitter_note(i, j);
    double eo, sl;
    history_push(i, ts.offset, ts.resolution, &eo, &sl);
    ts.offset = eo;
    samples[n++] = ts;
  }
  if (n < 2) return;   // nobody else measurable: keep the primary

  int used = 0;
  long long used_res = *resolution;
  if (calculate_offset(samples, n, avgtime, &used, &used_res) < 0)
    return;

  *resolution    = used_res;   // coarsest of the servers that survived consensus
  *min_rtt       = samples[0].rtt;
  for (int j = 1; j < n; j++)
    *min_rtt = min_d(*min_rtt, samples[j].rtt);
  *valid_servers = used;
}

// Measure all servers once: bisect the least-jitter server in full and
// validate the others with two bracket polls around its tick. Returns 0 on
// success, -1 when no usable time was obtained.
static int poll_servers(int argc, char *argv[], int precision,
  double *avgtime, long long *resolution, double *min_rtt,
  int *valid_servers) {
  char **urls  = argv + optind;
  int n_urls   = argc - optind;

  *valid_servers = 0;

  // Most reliable = least jitter seen across rounds; before the first
  // round there is no data, so start with the first URL. A strictly lower
  // min-jitter elsewhere wins, so the primary moves to the better server.
  int first = 0;
  for (int i = 1; i < n_urls; i++)
    if (server_minjitter[i] >= 0 &&
        (server_minjitter[first] < 0 || server_minjitter[i] < server_minjitter[first]))
      first = i;

  // Full bisection on the least-jitter server that responds; on failure
  // fall back to the others in command-line order, skipping known failures
  int best = -1;
  struct timesample ts = {0};
  double jitter = 0.0;
  long long tick = 0;

  for (int k = 0; k < n_urls && best < 0; k++) {
    int i = (first + k) % n_urls;
    if (k > 0 && server_jitter[i] < 0) continue;
    if (measure(urls[i], precision, &ts, &jitter, &tick) < 0)
      continue;
    best = i;
  }

  if (best < 0) {
    print_log(1, "No suitable servers available");
    return -1;
  }

  if (verbose)
    print_log(0, "%-25s | Offset: %lld ms | RTT: %lld ms | Jitter: %lld ms | Resolution: %lld ms",
      urls[best], to_ms(ts.offset), to_ms(ts.rtt), to_ms(jitter),
      to_ms((double)ts.resolution / NS_SEC));
  jitter_note(best, jitter);
  // Smooth the primary's offset over its sample history
  *avgtime = ts.offset;
  history_push(best, *avgtime, ts.resolution, avgtime, &drift_slope);
  drift_slope_valid = hist_n[best] >= HISTORY_MIN_TS;   // Theil-Sen slope is spike-robust
  *resolution = ts.resolution;
  *min_rtt = ts.rtt;
  *valid_servers = 1;

  // The window scales with the primary's resolution, but never below the
  // primary's RTT; above 0.5 s the two probes coincide modulo 1 s and the
  // flip test degenerates, so clamp below that
  long long window = 3 * ts.resolution;
  long long rtt_floor = (long long)(ts.rtt * NS_SEC);
  if (window < rtt_floor) window = rtt_floor;
  bool window_clamped = window >= NS_SEC / 2;
  if (window_clamped) window = NS_SEC / 2 - 1;

  bool disagree = false;
  for (int i = 0; i < n_urls; i++) {
    if (i == best) continue;

    double srtt = 0.0, sjit = 0.0;
    int rc = sanity_check(urls[i], tick, window, ts.offset, &srtt, &sjit);
    disagree |= rc > 0;
    if (rc != 0) {
      server_jitter[i] = -1;
      continue;
    }
    jitter_note(i, sjit);

    if (verbose)
      print_log(0, "%-25s | Sanity ok (within %lld ms) | RTT: %lld ms | Jitter: %lld ms",
        urls[i], to_ms((double)window / NS_SEC), to_ms(srtt), to_ms(sjit));
    (*valid_servers)++;
    *min_rtt = min_d(*min_rtt, srtt);
  }

  // Unreachable peers alone do not trigger this; one that answered and
  // disagreed does. A noisy primary alone does not either -- unless the
  // sanity window hit the clamp, in which case the bracket test cannot
  // discriminate and every peer "agrees" vacuously, so the single
  // measurement is not trusted.
  if ((disagree && *valid_servers == 1) || window_clamped) {
    print_log(1, "No server confirms %s, measuring all servers", urls[best]);
    consensus_fallback(urls, n_urls, precision, best, avgtime, resolution,
      min_rtt, valid_servers);
  }

  // Servers that agree with the primary share its offset, so *avgtime is the
  // primary's unless the fallback above replaced it
  return 0;
}

static void cleanup_and_exit(int code) {
  curl_global_cleanup();
  exit(code);
}

int main(int argc, char *argv[]) {
  int interval  = DEFAULT_MIN_SLEEP;
  int precision = parse_args(argc, argv);

  for (int i = 0; i < MAX_URLS; i++)
    server_minjitter[i] = -1;   // unknown until first measured

  start_run_mode();
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    print_log(1, "curl_global_init failed");
    exit(1);
  }

#ifdef WITH_NTP
  if (ntp_server && start_ntp_server() < 0)
    cleanup_and_exit(1);
#endif

  confirm_startup();

  do {
#ifdef WITH_NTP
    // The NTP child was reaped by the SIGCHLD handler; log it here,
    // where async-unsafe functions are allowed again
    if (ntp_died) {
      ntp_died = 0;
      print_log(1, "NTP server exited unexpectedly");
    }
#endif

    double avgtime = 0.0, rtt = 0.0;
    long long resolution = 0;

    int valid_servers = 0;
    int next = poll_servers(argc, argv, precision, &avgtime, &resolution, &rtt, &valid_servers) < 0
             ? -1 : update_clock(avgtime, resolution, rtt, interval);
#ifdef WITH_METRICS
    // Write after every poll, also a failed one, so the file never goes stale
    write_httpdate_metrics(avgtime, resolution, rtt, valid_servers);
#endif

    if (next < 0 && !daemon_mode)
      cleanup_and_exit(1);
    if (next >= 0)
      interval = next;

    if (daemon_mode)
      sleep(1 << interval);
  } while (daemon_mode);

  cleanup_and_exit(0);
}
