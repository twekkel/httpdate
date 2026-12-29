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
#include <limits.h>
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
#define VERSION                 "1.2.0"

// Prometheus metrics (-M) are a build-time feature, like the NTP server
#ifdef WITH_METRICS
#define OPTSTR_METRICS "M:"
#define USAGE_METRICS  " [-M dir]"
#else
#define OPTSTR_METRICS "M:"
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

#define HISTORY_LEN 8
// Rounds of history before the Theil-Sen fit is trusted: below this the
// estimate is the median of raw offsets. Tune here.
#define HISTORY_MIN_TS 5
// A consensus jump larger than this between rounds is an external clock
// step, not drift (500 PPM over the longest sleep is ~8 s): start over
#define HISTORY_JUMP 60.0
// Jitter scores are computed from this many of the most recent polls, so
// servers bisected at different precisions stay comparable
#define JITTER_SAMPLES 4
// -p is capped at MAX_PRECISION (parse_args); each bisection keeps the
// warm-up RTT plus one per poll, so this is the exact sample count
#define MAX_PRECISION 9
#define MAX_POLLS (1 + MAX_PRECISION)
// Retries per poll when the RTT spikes above the next bisection step
#define POLL_RETRIES 1
// Samples farther than this many MADs from the median are outliers
#define MAD_THRESHOLD 3.0

// Consensus-offset history: the estimate is a robust regression over the
// ring, so one spike-corrupted round does not move it
struct sample { double t, offset; };
static struct sample hist[HISTORY_LEN];
static int hist_n;

// Per-server ring of round jitters: the primary is the server with the
// lowest median jitter over recent rounds
static double server_jitter[MAX_URLS][HISTORY_LEN];
static int server_jitter_n[MAX_URLS];

// Drift estimate from the consensus history's regression slope (valid with
// enough samples)
static double drift_slope = 0.0;
static bool drift_slope_valid = false;

// Append v to a HISTORY_LEN ring, dropping the oldest entry when full
static void ring_push(void *ring, size_t elem, int *n, const void *v) {
  char *r = ring;
  if (*n == HISTORY_LEN)
    memmove(r, r + elem, (HISTORY_LEN - 1) * elem);
  else
    (*n)++;
  memcpy(r + (*n - 1) * elem, v, elem);
}

// A clock step invalidates all stored offsets: they were measured against
// the old clock. Slews are gradual: shift the stored samples by what was
// applied instead (done in update_clock).
static void history_clear_all(void) {
  hist_n = 0;
  drift_slope_valid = false;
}

static double now_s(void) {
  // CLOCK_REALTIME, not MONOTONIC: offsets are measured against the wall
  // clock, so their timestamps must be wall-clock too; an external step is
  // caught as a history jump in history_push
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / NS_SEC;
}

// Record one consensus measurement taken at time t and return the
// history-based estimate: the lower median of the raw offsets while the
// history is short (a Theil-Sen fit needs HISTORY_MIN_TS samples to reject
// a spike), then the Theil-Sen median-slope fit evaluated at t, the newest
// sample's time, so a spike on the newest round has no leverage and a
// constant drift does not bias the estimate by half the window.
// estimate.slope is the offset change per second (the clock's fractional
// frequency); it is only meaningful once the Theil-Sen fit is used.
struct estimate { double offset, slope; };

static struct estimate history_push(double offset, double t) {
  // An external step of the wall clock (admin, VM resume) shifts all later
  // offsets by the step amount, invalidating the stored samples just like
  // our own set_clock does. Detect the jump and start over instead of
  // training the regression on the old clock for HISTORY_LEN rounds.
  if (hist_n > 0 && dabs(offset - hist[hist_n - 1].offset) > HISTORY_JUMP)
    history_clear_all();
  ring_push(hist, sizeof *hist, &hist_n, &(struct sample){ t, offset });
  struct sample *h = hist;

  int n = hist_n;
  double offs[HISTORY_LEN];
  for (int j = 0; j < n; j++)
    offs[j] = h[j].offset;
  insert_sort(offs, n);

  if (n < HISTORY_MIN_TS) {
    // Lower median: with a spike on the newest sample the spike is the max
    return (struct estimate){ offs[(n - 1) / 2], 0.0 };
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
  if (ns == 0)   // all samples share a timestamp: no slope information
    return (struct estimate){ offs[(n - 1) / 2], 0.0 };
  insert_sort(slopes, ns);
  double slope = slopes[ns / 2];
  double inter[HISTORY_LEN];
  for (int j = 0; j < n; j++)
    inter[j] = h[j].offset - slope * h[j].t;
  insert_sort(inter, n);
  // Evaluate at the newest sample's time: median slope and intercept stay
  // robust against a spike there, and the estimate is current, not lagging
  return (struct estimate){ inter[n / 2] + slope * t, slope };
}

// Record one round's jitter into the server's ring
static void jitter_note(int i, double j) {
  ring_push(server_jitter[i], sizeof **server_jitter, &server_jitter_n[i], &j);
}

// Median jitter over a server's recent rounds; -1 if no measurements yet
static double server_median_jitter(int i) {
  int n = server_jitter_n[i];
  if (n == 0) return -1.0;
  double tmp[HISTORY_LEN];
  for (int j = 0; j < n; j++)
    tmp[j] = server_jitter[i][j];
  insert_sort(tmp, n);
  return tmp[n / 2];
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

  // Integer arithmetic: a double fold can round tv_nsec to 1e9 (EINVAL)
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

// Apply a frequency correction for drift, weighted by confidence; *applied
// gets the actual kernel freq change in 65536ths-of-ppm units (after the
// clamps), so the caller can rebase the history
static int adjust_freq(double drift, double confidence, long *applied) {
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
  long before = tmx.freq;
  tmx.freq = (long)clampd((double)(tmx.freq + delta), -MAX_DRIFT, MAX_DRIFT);
  tmx.modes = MOD_FREQUENCY;

  if (adjtimex(&tmx) < 0) {
    print_log(1, "Frequency change failed: %s", strerror(errno));
    return -1;
  }

  if (applied) *applied = tmx.freq - before;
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

static void setup_curl_handle(CURL *curl, struct curl_slist **list, const char *url, char *remotetime) {
  *list = curl_slist_append(*list, "Cache-Control: no-cache");

  if (proxy)
    curl_easy_setopt(curl, CURLOPT_PROXY, proxy);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, *list);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, get_remote_time);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, remotetime);
  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, ip_resolve);
  curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
  curl_easy_setopt(curl, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "httpdate/"VERSION);

  // -t: large time offset makes certificates look invalid
  if (!cert_mode || !sanity_mode) {
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
  }

  if (verbose > 2)
    curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
}

// Robust round jitter: median of (rtt - min) over the scored requests, so
// one spiked poll cannot inflate it. bisect passes a fixed number of the
// most recent polls (JITTER_SAMPLES): the median's distribution depends on
// the sample count, and servers are polled at different precisions
static double jitter_stat(const long long rtts[], int n, long long min_ns) {
  double d[MAX_POLLS];
  for (int j = 0; j < n; j++)
    d[j] = (double)(rtts[j] - min_ns) * 1e-9;
  insert_sort(d, n);
  return d[n / 2];
}

// Measure the offset of one server by bisecting the local second boundary.
// *resolution receives the uncertainty of the offset (never finer than the
// robust RTT jitter), *jitter the robust RTT spread of the scored polls.
// Returns 0 on success, -1 on failure.
static int bisect(const char *url, int precision, double *offset, double *rtt,
  long long *resolution, double *jitter) {
  CURL *curl = NULL;
  struct curl_slist *list = NULL;
  CURLcode res;
  struct timespec wake;
  char remotetime[21] = {0};
  int ret = -1;
  long long total_ns = 0;
  long long min_ns = 0, max_ns = 0;
  long long sec_offset = 0, first_offset = 0, prev_offset = 0;
  long long nap = NS_SEC;
  long long rtt_ns = 0;
  long long when = nap >> precision;
  long long target;
  long long rtts[MAX_POLLS];
  int polls = 0, rn = 0;

  curl = curl_easy_init();
  if (!curl) return -1;

  setup_curl_handle(curl, &list, url, remotetime);

  // Eliminate connection setup time (DNS, TCP, TLS) before the poll loop.
  res = curl_easy_perform(curl);
  if (res != CURLE_OK) {
    print_log(1, "failed: %s %s", url, curl_easy_strerror(res));
    goto cleanup;
  }
  rtt_ns = get_rtt(curl);
  min_ns = max_ns = rtt_ns;
  rtts[rn++] = rtt_ns;

  do {
    if (verbose > 1)
      print_log(0, "bisect: %i, when: %09lli", polls, when);

    int retries = POLL_RETRIES;
  retry:
    // Wait till we reach the desired time, "when" - latency; compensate with
    // the minimum RTT seen so far, so one spiked poll cannot misplace the
    // next one
    target = (when - min_ns / 2) % NS_SEC;
    if (target < 0) target += NS_SEC;

    // Absolute wake time: next moment the wall clock reads "target" ns
    clock_gettime(CLOCK_REALTIME, &wake);
    if (wake.tv_nsec > target) wake.tv_sec++;
    wake.tv_nsec = target;

    // Local second in which the request reaches the server
    time_t local_sec = wake.tv_sec + ((long long)wake.tv_nsec + min_ns / 2) / NS_SEC;

    // clock_nanosleep returns the error number, not -1/errno
    int sleep_rc;
    while ((sleep_rc = clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &wake, NULL)) == EINTR)
      ;
    if (sleep_rc != 0) {
      print_log(1, "%s clock_nanosleep: %s", url, strerror(sleep_rc));
      goto cleanup;
    }

    remotetime[0] = '\0';
    res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
      print_log(1, "failed: %s %s", url, curl_easy_strerror(res));
      goto cleanup;
    }

    // rtt_ns contains round trip time in nanoseconds
    rtt_ns = get_rtt(curl);
    long long half = llabs(nap) >> 1;
    bool spiked = rtt_ns - min_ns > half;
    // A spiked poll arrives late enough to cross the second boundary, so its
    // tick is unreliable. Retry the same "when"; if the retry also spikes,
    // keep the current direction instead of accepting a flipped tick.
    if (spiked && retries > 0) {
      retries--;
      if (verbose > 1)
        print_log(0, "%s poll spiked %lld ms, retrying", url,
          rtt_ns / 1000000L);
      goto retry;
    }
    if (spiked && polls == 0) {
      print_log(1, "%s poll spiked %lld ms, no reliable first sample", url,
        rtt_ns / 1000000L);
      goto cleanup;
    }
    if (spiked && verbose > 1)
      print_log(0, "%s poll spiked %lld ms, ignoring tick", url,
        rtt_ns / 1000000L);
    rtts[rn++] = rtt_ns;
    if (rtt_ns < min_ns) min_ns = rtt_ns;
    if (rtt_ns > max_ns) max_ns = rtt_ns;
    total_ns += rtt_ns;

    if (remotetime[0] == '\0') {
      print_log(1, "%s no valid timestamp", url);
      goto cleanup;
    }

    sec_offset = offset_sec(remotetime, local_sec);
    if (sec_offset == LLONG_MAX) {
      print_log(1, "%s unknown time format", url);
      goto cleanup;
    }

    polls++;

    // Right-shifting a negative long long is implementation-defined
    nap = nap < 0 ? -half : half;
    if (polls > 1) {
      if (!spiked && sec_offset != prev_offset) nap = -nap;
    } else {
      first_offset = sec_offset;
    }
    if (!spiked) prev_offset = sec_offset;

    if (verbose > 1)
      print_log(0, "%-25s %s (%lld ms) => %lld", url, remotetime,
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

  *offset = -(double)first_offset + 1.0 - (double)when / (double)NS_SEC;

  // Average RTT is only used to weight the servers in main()
  *rtt = (double)total_ns / polls * 1e-9;
  // Score a fixed number of the most recent polls, so servers bisected at
  // different precisions get comparable jitter scores
  int js = rn < JITTER_SAMPLES ? rn : JITTER_SAMPLES;
  long long jmin = rtts[rn - js];
  for (int j = rn - js + 1; j < rn; j++)
    if (rtts[j] < jmin) jmin = rtts[j];
  *jitter = jitter_stat(rtts + rn - js, js, jmin);
  // Never report a finer resolution than the robust jitter; the raw
  // max-min spread is dominated by single spiked polls, so it only stops
  // the bisection above
  long long res_ns = NS_SEC >> polls;
  long long jit_ns = (long long)(*jitter * NS_SEC);
  if (jit_ns > res_ns) res_ns = jit_ns;
  *resolution = res_ns;

  ret = 0;

cleanup:
  if (curl) curl_easy_cleanup(curl);
  if (list) curl_slist_free_all(list);   // the header list must outlive the handle

  return ret;
}

// *used_res gets the coarsest resolution among the samples that survived
// the outlier filter, so the reported uncertainty describes the consensus,
// not a dropped sample. If the primary (index primary, -1 for none) survives,
// its offset leads the estimate.
static int calculate_offset(struct timesample samples[], int valid_samples,
  int primary, double *out, int *used_samples, long long *used_res) {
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
  double threshold = MAD_THRESHOLD * mad;
  // Resolutions are ns, so they fit a double exactly: reuse tmp (its MAD
  // contents are no longer needed) to find the median via insert_sort
  for (int j = 0; j < valid_samples; j++)
    tmp[j] = (double)samples[j].resolution;
  insert_sort(tmp, valid_samples);
  double res_floor = tmp[valid_samples / 2] / NS_SEC;
  if (threshold < res_floor) threshold = res_floor;

  double center = median_offset;
  // An even split can put both the upper median and MAD in the wrong
  // cluster. Prefer the primary's tied cluster; otherwise use the lowest-RTT
  // member of a tied cluster.
  if (valid_samples >= 4 && valid_samples % 2 == 0) {
    int support[MAX_URLS] = {0};
    int max_support = 0;
    for (int i = 0; i < valid_samples; i++) {
      for (int j = 0; j < valid_samples; j++)
        if (dabs(samples[i].offset - samples[j].offset) <= res_floor)
          support[i]++;
      if (support[i] > max_support) max_support = support[i];
    }
    if (max_support * 2 == valid_samples) {
      int best = -1;
      if (primary >= 0 && primary < valid_samples &&
          support[primary] == max_support)
        best = primary;
      else
        for (int i = 0; i < valid_samples; i++)
          if (support[i] == max_support &&
              (best < 0 || samples[i].rtt < samples[best].rtt))
            best = i;
      center = samples[best].offset;
      threshold = res_floor;
    }
  }

  double weighted_sum = 0.0;
  double total_weight = 0.0;
  int used = 0;
  long long max_used_res = 0;
  bool primary_used = false;

  for (int j = 0; j < valid_samples; j++) {
    if (dabs(samples[j].offset - center) > threshold) {
      if (verbose)
        print_log(0, "%-25s | Dropping outlier: %lld ms from consensus",
          samples[j].url, to_ms(samples[j].offset - center));
      continue;
    }

    if (j == primary)
      primary_used = true;
    // Weight by inverse RTT; the 1 ms floor avoids division by zero
    double weight = 1.0 / (samples[j].rtt + 0.001);
    weighted_sum += samples[j].offset * weight;
    total_weight += weight;
    used++;
    if (samples[j].resolution > max_used_res) max_used_res = samples[j].resolution;
  }

  // Without a primary, do not let higher-RTT samples outvote a filtered
  // lowest-RTT path. Fail closed and retry rather than guess the cluster.
  if (primary < 0 && valid_samples >= 3) {
    int lowest = 0;
    for (int j = 1; j < valid_samples; j++)
      if (samples[j].rtt < samples[lowest].rtt) lowest = j;
    if (dabs(samples[lowest].offset - center) > threshold)
      return -1;
  }

  if (total_weight <= 0)
    return -1;

  *used_samples = used;
  *used_res = max_used_res;
  // The primary is bisected finest; the coarser peers cannot resolve a small
  // offset, so they only reject false tickers and the primary leads
  *out = primary_used ? samples[primary].offset : weighted_sum / total_weight;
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
         "  -t    disable time/cert sanity check (limit: %ld s)\n"
         "  -v    show version\n"
         "  -x    adjust time and frequency to correct clock drift (daemon mode)\n",
         DEFAULT_PRECISION, MAX_OFFSET);
}

#ifdef WITH_NTP
// Stop the NTP server child, so it does not outlive this process
static void stop_ntp_server(void) {
  // Snapshot: ntp_pid may change before the kill -- kill(-1) hits everything
  pid_t pid = (pid_t)ntp_pid;
  if (pid > 0) {
    kill(pid, SIGTERM);
    // Wait until the child is gone, so UDP port 123 is free again
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR);
    ntp_pid = -1;
  }
}

// Stop the NTP child, then re-raise
static void handle_signal(int sig) {
  int saved_errno = errno;
  sigset_t chld;
  sigemptyset(&chld);
  sigaddset(&chld, SIGCHLD);
  sigprocmask(SIG_BLOCK, &chld, NULL);
  stop_ntp_server();
  errno = saved_errno;
  signal(sig, SIG_DFL);
  raise(sig);
}

// Clear ntp_pid only when waitpid actually reaped the NTP child
static void handle_sigchld(int sig) {
  (void)sig;
  int saved_errno = errno;
  pid_t pid;
  while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
    if (pid == (pid_t)ntp_pid) {
      ntp_pid = -1;
      ntp_died = 1;
    }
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
  sa.sa_flags = SA_NOCLDSTOP;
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

  // In sync: re-arm sanity and cert check, increase interval
  if (dabs(avgtime) <= threshold) {
    sanity_mode = true;
    if (verbose || !daemon_mode)   // same visibility as the "Offset:" line above
      print_log(0, "Offset %lld ms within resolution %lld ms, no adjustment",
        to_ms(avgtime), to_ms((double)resolution / NS_SEC));
    return interval < DEFAULT_MAX_SLEEP ? interval + 1 : interval;
  }

  // Avoid bouncing between upper/lower limit when (almost) in sync; keep
  // the undamped offset for the drift fallback below
  double raw_avgtime = avgtime;
  if (dabs(avgtime) < 1.0 && sync_mode != SYNC_MODE_SET) avgtime /= 2;

  // Too large to slew (adjtime is ~0.5 ms/s): step instead of slewing
  if (is_slew_mode() && dabs(avgtime) > STEP_THRESHOLD) {
    // In daemon mode, never step on a single round: one bogus Date from a
    // lone server (within the sanity limit) would step the clock at once.
    // -t disables the sanity check, and with it this guard: the operator
    // accepted arbitrary offsets, so the first round already steps
    if (daemon_mode && sanity_mode && hist_n < 2) {
      print_log(0, "Offset %lld ms over step threshold, waiting for a confirming round",
        to_ms(avgtime));
      return DEFAULT_MIN_SLEEP;
    }
    int ret = set_clock(avgtime);
    if (ret == 0) {
      history_clear_all();   // stored offsets were measured against the old clock
      sanity_mode = true;    // the step proves the clock was wrong; re-arm the sanity check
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
    for (int j = 0; j < hist_n; j++)
      hist[j].offset -= avgtime;
  }

  if (daemon_mode && is_drift_mode()) {
    if (starttime) {
      // Calculate systematic clock drift: prefer the consensus history's
      // regression slope; fall back to the raw (undamped) offset over
      // elapsed time with a single sample
      double elapsed = (double)(time(NULL) - starttime);
      double drift = drift_slope_valid ? drift_slope : raw_avgtime / elapsed;
      print_log(0, "Drift %.2f PPM, %.2f s/day", drift * 1e6, drift * 86400);

      // Adjust the clock frequency, weighted by elapsed time
      long freq_delta = 0;
      if (adjust_freq(drift, elapsed / (elapsed + DRIFT_TAU), &freq_delta) < 0)
        print_log(1, "Frequency change failed");
      else {
        // The new rate changes future offsets: rebase the stored samples as
        // if it had always been active, so the regression is not trained on
        // the old clock rate for HISTORY_LEN rounds
        double t_now = now_s();
        double frac = (double)freq_delta / DRIFT_TO_FREQ;
        for (int j = 0; j < hist_n; j++)
          hist[j].offset -= frac * (hist[j].t - t_now);
      }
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
    "# HELP httpdate_offset_seconds Last measured clock offset (positive: local clock behind; NaN if the last poll failed).\n"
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
            precision < 1 || precision > MAX_PRECISION) {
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

// Measure all servers once and combine them into one offset and resolution:
// the least-jitter server (the primary) is bisected at full precision, the
// peers at a coarser precision since their offsets only feed the consensus.
// The consensus offset is then smoothed once over its own history. Returns
// 0 on success, -1 when no usable time was obtained.
static int poll_servers(int argc, char *argv[], int precision,
  double *avgtime, long long *resolution, double *min_rtt,
  int *valid_servers) {
  char **urls = argv + optind;
  int n_urls  = argc - optind;
  struct timesample samples[MAX_URLS] = {0};
  int valid_samples = 0;

  *valid_servers = 0;

  // Most reliable = lowest score (median jitter); before
  // the first round there is no data, so start with the first URL. A
  // strictly lower score elsewhere wins, so the primary moves to the
  // server with the best history.
  int first = 0;
  for (int i = 1; i < n_urls; i++) {
    double si = server_median_jitter(i), sf = server_median_jitter(first);
    if (si >= 0 && (sf < 0 || si < sf))
      first = i;
  }

  long long primary_res = 0;
  int primary_sample = -1;
  for (int i = 0; i < n_urls; i++) {
    // While the history is being built there is no smoothing to catch a false
    // ticker, so bisect everyone at full precision; afterwards peers only
    // gate gross lies and are bisected coarser than the primary
    int p = (i == first || hist_n < HISTORY_MIN_TS) ? precision
                       : (precision > DEFAULT_PRECISION ? DEFAULT_PRECISION : precision);
    struct timesample ts = {0};
    double jitter = 0.0;
    if (bisect(urls[i], p, &ts.offset, &ts.rtt, &ts.resolution, &jitter) < 0) {
      jitter_note(i, 1e9);   // failed round: sink the score, don't freeze it
      continue;
    }
    if (sanity_mode && dabs(ts.offset) > MAX_OFFSET) {
      if (verbose)
        print_log(0, "%-25s | Offset exceeds %ld s, ignored", urls[i], MAX_OFFSET);
      jitter_note(i, 1e9);   // lying server: sink the score too
      continue;
    }
    jitter_note(i, jitter);
    if (verbose)
      print_log(0, "%-25s | Offset: %lld ms | RTT: %lld ms | Jitter: %lld ms | Resolution: %lld ms",
        urls[i], to_ms(ts.offset), to_ms(ts.rtt), to_ms(jitter),
        to_ms((double)ts.resolution / NS_SEC));
    if (i == first) {
      primary_res = ts.resolution;
      primary_sample = valid_samples;
    }
    ts.url = urls[i];
    samples[valid_samples++] = ts;
  }

  if (valid_samples == 0) {
    print_log(1, "No suitable servers available");
    return -1;
  }

  // The lowest RTT is the most accurate server
  *min_rtt = samples[0].rtt;
  for (int j = 1; j < valid_samples; j++)
    if (samples[j].rtt < *min_rtt) *min_rtt = samples[j].rtt;

  int used = 0;
  long long used_res = 0;
  if (calculate_offset(samples, valid_samples, primary_sample,
                       avgtime, &used, &used_res) < 0) {
    print_log(1, "No servers passed consensus filters");
    return -1;
  }
  // The primary's resolution is what the clock is steered to; the consensus
  // resolution only serves as fallback when the primary poll failed
  *resolution    = primary_res > 0 ? primary_res : used_res;
  *valid_servers = used;

  // Smooth the consensus offset over its own history, once: the filtered
  // estimate is what gets applied, and its Theil-Sen slope is the drift
  // estimate, robust across all servers
  struct estimate ce = history_push(*avgtime, now_s());
  *avgtime = ce.offset;
  drift_slope = ce.slope;
  drift_slope_valid = hist_n >= HISTORY_MIN_TS;
  return 0;
}

int main(int argc, char *argv[]) {
  int interval  = DEFAULT_MIN_SLEEP;
  int precision = parse_args(argc, argv);

  start_run_mode();
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    print_log(1, "curl_global_init failed");
    exit(1);
  }

#ifdef WITH_NTP
  if (ntp_server && start_ntp_server() < 0) {
    curl_global_cleanup();
    exit(1);
  }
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

    if (next < 0 && !daemon_mode) {
      curl_global_cleanup();
      exit(1);
    }
    if (next >= 0)
      interval = next;
    else
      interval = DEFAULT_MIN_SLEEP;

    if (daemon_mode)
      sleep(1 << interval);
  } while (daemon_mode);

  curl_global_cleanup();
  return 0;
}
