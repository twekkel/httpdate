#!/bin/sh
# Local test suite for httpdate: synthetic servers on 127.0.0.1 only,
# no external network needed. Run with: make check
set -u
cd "$(dirname "$0")/.."

BIN=./httpdate
OUT=/tmp/httpdate_test.out
PIDS=""
PASS=0; FAIL=0; SKIP=0

# One fixed port per server role (see noise_server.py): two good, jitter,
# spike, boundary, badclock (+5 s), hang, alt (alternating delay), baddate,
# nodate, huge (+2000 s, past the sanity limit)
G0=http://127.0.0.1:8941; G1=http://127.0.0.1:8942; JU=http://127.0.0.1:8943
SP=http://127.0.0.1:8944; BC=http://127.0.0.1:8945; HG=http://127.0.0.1:8946
AL=http://127.0.0.1:8947; BD=http://127.0.0.1:8948; ND=http://127.0.0.1:8949
HU=http://127.0.0.1:8950; SP1=http://127.0.0.1:8951
BND=http://127.0.0.1:8953

cleanup() { for p in $PIDS; do kill "$p" 2>/dev/null; done; rm -f /tmp/h2key.pem /tmp/h2cert.pem; }
trap cleanup EXIT
start() { python3 tests/noise_server.py "$1" "$2" & PIDS="$PIDS $!"; }

ok()   { PASS=$((PASS+1)); echo "ok   - $1"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL - $1"; tail -8 $OUT | sed 's/^/       /'; }
skip() { SKIP=$((SKIP+1)); echo "skip - $1"; }

# Wait until a port accepts TCP connections; returns 1 on timeout. Sends no
# HTTP request, so request-counting servers (spike1, alt) keep a deterministic
# state, and the hang server (never answers HTTP) can still be waited for.
wait_port() {
  i=0
  while [ $i -lt 25 ]; do
    if python3 -c "import socket,sys; s=socket.socket(); s.settimeout(1); sys.exit(s.connect_ex(('127.0.0.1', $1)))" 2>/dev/null; then
      return 0
    fi
    i=$((i+1)); sleep 0.2
  done
  return 1
}

# run_case <name> <max-abs-offset-ms> <must-appear|-> <want-exit> <timeout-s> <httpdate args...>
run_case() {
  name=$1; max=$2; pat=$3; want=$4; tmo=$5; shift 5
  timeout "$tmo" $BIN -d "$@" >$OUT 2>&1
  rc=$?
  off=$(sed -n 's/^Offset: \(-\?[0-9][0-9]*\) ms$/\1/p' $OUT | tail -1)
  good=1
  [ "$rc" = "$want" ] || good=0
  if [ -n "$off" ]; then
    a=$(awk -v o="$off" 'BEGIN{print (o<0?-o:o)}')
    [ "$a" -le "$max" ] || good=0
  else good=0; fi
  if [ "$pat" != "-" ] && ! grep -qe "$pat" $OUT; then good=0; fi
  if [ "$good" = 1 ]; then ok "$name (offset ${off} ms)"
  else bad "$name (offset '${off}' ms, rc=$rc want $want, bound ${max} ms)"; fi
}

# fail_case <name> <must-appear> <want-exit> <httpdate args...> (one-shot)
fail_case() {
  name=$1; pat=$2; want=$3; shift 3
  timeout 90 $BIN -d "$@" >$OUT 2>&1
  rc=$?
  if [ "$rc" = "$want" ] && grep -qe "$pat" $OUT; then ok "$name"
  else bad "$name (wanted '$pat' rc=$want, got rc=$rc)"; fi
}

# err_case <name> <must-appear> <want-exit> <httpdate args...>: option errors
# exit before any network use, so no server needs to be running
err_case() {
  name=$1; pat=$2; want=$3; shift 3
  $BIN "$@" >$OUT 2>&1
  rc=$?
  if [ "$rc" = "$want" ] && grep -qe "$pat" $OUT; then ok "$name"
  else bad "$name (wanted '$pat' rc=$want, got rc=$rc)"; fi
}

# Unit test for the history filter and the jitter statistic (no network)
if cc -Wall -std=c11 -Wno-return-type -I. tests/history_test.c log.c utils.c \
     -o /tmp/httpdate_hist_test -lcurl 2>/tmp/hist_cc.err && /tmp/httpdate_hist_test; then
  ok "history/jitter unit test"
else
  bad "history/jitter unit test"; cat /tmp/hist_cc.err
fi

# Regression test for the SIGCHLD handler (a stopped/continued child must not
# clear ntp_pid); needs the WITH_NTP objects
if cc -Wall -std=c11 -DWITH_NTP -I. tests/sigchld_test.c log.c utils.c ntpd.c \
     -o /tmp/httpdate_sigchld_test -lcurl 2>/tmp/sig_cc.err && /tmp/httpdate_sigchld_test; then
  ok "sigchld handler unit test"
else
  bad "sigchld handler unit test"; cat /tmp/sig_cc.err
fi

# Option validation: rejected combinations and bad values, with clear errors
err_case "invalid -p 0 rejected"  "precision must be between 1 and 9" 1 -p 0 $G0
err_case "invalid -p 10 rejected" "precision must be between 1 and 9" 1 -p 10 $G0
err_case "-a and -s mutually exclusive" "mutually exclusive" 1 -a -s $G0
err_case "-4 and -6 mutually exclusive" "mutually exclusive" 1 -4 -6 $G0
err_case "-D and -F mutually exclusive" "mutually exclusive" 1 -D -F $G0
err_case "-s not valid with -D" "not valid in daemon mode" 1 -s -D $G0
err_case "-S requires daemon mode" "only valid in daemon mode" 1 -S $G0
err_case "too many URLs rejected" "Too many URLs" 1 $G0 $G0 $G0 $G0 $G0 $G0 $G0 $G0 $G0
err_case "no URLs -> usage" "Usage:" 1
err_case "-v prints version" "httpdate version" 0 -v

start good 8941; start good 8942; start jitter 8943; start spike 8944
start badclock 8945; start hang 8946; start alt 8947; start baddate 8948
start nodate 8949; start huge 8950; start spike1 8951
start boundary 8953
# HTTP/2 test server: HTTPS + ALPN h2 with a self-signed cert (httpdate -c).
# No C changes: libcurl negotiates h2 and decodes HPACK transparently.
H2P=8952
if openssl req -x509 -newkey rsa:2048 -keyout /tmp/h2key.pem -out /tmp/h2cert.pem \
     -days 1 -nodes -subj /CN=localhost 2>/dev/null; then
  python3 tests/h2_server.py $H2P /tmp/h2cert.pem /tmp/h2key.pem & PIDS="$PIDS $!"
fi
for p in 8941 8942 8943 8944 8945 8946 8947 8948 8949 8950 8951 8953 $H2P; do
  wait_port $p || bad "server on port $p did not start"
done

run_case "single good server"                     125 - 0 90 $G0
run_case "two good servers"                       125 - 0 90 $G0 $G1
run_case "three servers incl. jitter peer"         125 - 0 90 $G0 $G1 $JU
run_case "jittery peer does not corrupt consensus"  125 - 0 90 $AL $G0 $G1
run_case "bad clock (+5 s) as primary -> rejected"  125 "Dropping outlier" 0 90 $BC $G0 $G1
run_case "bad clock as peer -> rejected"          125 "Dropping outlier" 0 90 $G0 $G1 $BC
run_case "jittery primary at -p 9"               250 - 0 90 -p 9 $AL $G0 $G1
run_case "jittery primary, consensus still fine" 125 - 0 90 $JU $G0
run_case "jitter/spike peers handled"              125 - 0 90 $G0 $SP $JU
# the extra -d is required: the retry message prints only at verbose > 1
run_case "spiked poll retried, full -p 9 kept"     125 "retrying" 0 90 -d -p 9 $SP1
run_case "boundary spike retried before tick acceptance" 125 "retrying" 0 90 -d -p 3 $BND
run_case "IPv4 forced (-4)"                       125 - 0 90 -4 $G0
fail_case "IPv6-only resolution fails against IPv4 server" \
  "No suitable servers available" 1 -6 $G0
# HTTP/2: the extra -d -d make curl log its verbose output so the pattern
# proves h2 was negotiated, not silently fallen back to HTTP/1.1
run_case "HTTP/2 date header parsed (h2 via ALPN)" 125 "using HTTP/2" 0 90 \
  -d -d -c https://127.0.0.1:$H2P

run_case "unresponsive server skipped"           125 - 0 90 $HG $G0
fail_case "all servers down -> failure" "No suitable servers available" 1 \
  http://127.0.0.1:8999 http://127.0.0.1:8998

# Invalid Date headers are rejected per server; the good server still wins
run_case "garbage Date rejected, good server used"   125 "unknown time format" 0 90 $BD $G0
run_case "missing Date rejected, good server used"   125 "no valid timestamp" 0 90 $ND $G0
fail_case "all servers with invalid Date -> failure" "No suitable servers available" 1 $BD $ND

# A clock past the sanity limit (+-1000 s) is ignored outright; -t disables
# that guard, so the huge offset is then accepted (one-shot mode never
# touches the clock, so this is safe to test)
run_case "huge clock ignored by sanity check" 125 "exceeds 1000 s" 0 90 $HU $G0
fail_case "huge clock alone -> failure" "No suitable servers available" 1 $HU
run_case "-t disables the sanity check" 2001000 - 0 90 -t $HU

# Daemon mode in the foreground: first round completes, then it sleeps.
# timeout kills it, hence want-exit 124.
run_case "daemon foreground (-F) first round" 125 - 124 15 -F $G0

# A >1 s offset in daemon mode waits for a confirming round before stepping.
# The guard must block the step; the clock check catches a regression that
# would otherwise step the host clock by +5 s. A step shows up as realtime
# moving against the monotonic clock, not as elapsed time.
clock_ref() { python3 -c "import time; print(int(time.time()), time.monotonic())"; }
set -- $(clock_ref); rt0=$1; mu0=$2
run_case "daemon waits for confirming round over step threshold" 6000 \
  "waiting for a confirming round" 124 15 -F $BC
set -- $(clock_ref); rt1=$1; mu1=$2
step=$(awk -v r0=$rt0 -v m0=$mu0 -v r1=$rt1 -v m1=$mu1 \
  'BEGIN{d=(r1-r0)-(m1-m0); print (d<0?-d:d)}')
if awk -v s="$step" 'BEGIN{exit (s<=2)?0:1}'; then
  ok "confirming-round guard left the host clock unchanged (step ${step}s)"
else bad "confirming-round guard let the host clock step ${step}s"; fi

# -D daemonize: the parent exits 0 only after the child confirms startup
timeout 15 $BIN -D $G0 >$OUT 2>&1
rc=$?
sleep 1
if [ "$rc" = 0 ] && pgrep -f "$BIN -D" >/dev/null 2>&1; then
  ok "-D daemonizes and confirms startup"
else bad "-D daemonizes and confirms startup (rc=$rc)"; fi
pkill -f "$BIN -D" 2>/dev/null

# Metrics: -M writes httpdate.prom atomically; a failed poll reports NaN
MET=/tmp/httpdate_met; rm -rf $MET; mkdir $MET
timeout 90 $BIN -d -M $MET $G0 >$OUT 2>&1
if [ -f $MET/httpdate.prom ] && [ ! -f $MET/httpdate.prom.tmp ] && \
   grep -qE "^httpdate_offset_seconds -?[0-9]" $MET/httpdate.prom && \
   grep -q "positive: local clock behind" $MET/httpdate.prom; then
  ok "metrics file written atomically, gauges present"
else bad "metrics file written atomically, gauges present"; fi
timeout 90 $BIN -d -M $MET http://127.0.0.1:8999 >$OUT 2>&1
if grep -q "^httpdate_offset_seconds NaN" $MET/httpdate.prom; then
  ok "failed poll reports NaN"
else bad "failed poll reports NaN"; fi

# Regression: a metrics dir whose "<dir>/httpdate.prom.tmp" exceeds PATH_MAX
# (4096) must be rejected with a clear error, not silently truncated.
# len(dir) = 4080 -> path = 4093 fits, path + ".tmp" = 4097 does not.
DEEP=$(python3 - <<'EOF'
import os
prefix = "/tmp/httpdate_deep/"
target = 4080
p = prefix
while len(p) < target:
    room = target - len(p)
    if p != prefix:
        room -= 1                  # separating slash
    if room <= 0:
        break
    step = min(200, room)
    p += ("" if p == prefix else "/") + "d" * step
assert len(p) == target, len(p)
os.makedirs(p, exist_ok=True)
print(p)
EOF
)
if [ -z "$DEEP" ]; then
  bad "overlong metrics path test setup failed"
else
  timeout 90 $BIN -d -M "$DEEP" $G0 >$OUT 2>&1
  rc=$?
  if [ "$rc" = 0 ] && grep -q "Metrics path too long" $OUT; then
    ok "overlong metrics path rejected with a clear error"
  else bad "overlong metrics path rejected with a clear error (rc=$rc)"; fi
  rm -rf /tmp/httpdate_deep
fi

# A build without WITH_METRICS must reject -M with a clear error
if cc -Wall -std=c11 -O2 -o /tmp/httpdate_nom httpdate.c log.c utils.c -lcurl 2>/tmp/nom_cc.err; then
  /tmp/httpdate_nom -M /tmp $G0 >$OUT 2>&1
  rc=$?
  if [ "$rc" = 1 ] && grep -q "metrics support not compiled in" $OUT; then
    ok "-M without WITH_METRICS gives clear error"
  else bad "-M without WITH_METRICS gives clear error (rc=$rc)"; fi
else bad "-M without WITH_METRICS gives clear error (compile failed)"; cat /tmp/nom_cc.err; fi

# NTP smoke test. As root it would bind :123 and mark the kernel clock
# synchronized (set_status), so skip it there; as non-root with
# cap_net_bind_service it exercises the full path without host side effects.
if [ "$(id -u)" = 0 ]; then
  skip "NTP server starts (-S) [skipped as root: would mutate kernel clock state]"
else
  timeout 6 $BIN -F -d -S $G0 >$OUT 2>&1
  if grep -q "NTP server started" $OUT; then ok "NTP server starts (-S)"
  elif grep -q "bind:" $OUT; then skip "NTP server starts (-S) [port 123 bind needs cap_net_bind_service]"
  else bad "NTP server starts (-S)"; fi
fi

echo "-----"
echo "passed: $PASS  failed: $FAIL  skipped: $SKIP"
[ "$FAIL" = 0 ]
