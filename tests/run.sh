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
# spike, badclock (+5 s), hang, alt (alternating delay), baddate, nodate,
# huge (+2000 s, past the sanity limit)
G0=http://127.0.0.1:8941; G1=http://127.0.0.1:8942; JU=http://127.0.0.1:8943
SP=http://127.0.0.1:8944; BC=http://127.0.0.1:8945; HG=http://127.0.0.1:8946
AL=http://127.0.0.1:8947; BD=http://127.0.0.1:8948; ND=http://127.0.0.1:8949
HU=http://127.0.0.1:8950; SP1=http://127.0.0.1:8951

cleanup() { for p in $PIDS; do kill "$p" 2>/dev/null; done; }
trap cleanup EXIT
start() { python3 tests/noise_server.py "$1" "$2" & PIDS="$PIDS $!"; }

ok()   { PASS=$((PASS+1)); echo "ok   - $1"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL - $1"; tail -8 $OUT | sed 's/^/       /'; }
skip() { SKIP=$((SKIP+1)); echo "skip - $1"; }

# run_case <name> <max-abs-offset-ms> <must-appear|-> <httpdate args...>
run_case() {
  name=$1; max=$2; pat=$3; shift 3
  timeout ${T:-90} $BIN -d "$@" >$OUT 2>&1
  off=$(sed -n 's/^Offset: \(-\?[0-9][0-9]*\) ms$/\1/p' $OUT | tail -1)
  ok=0
  if [ -n "$off" ]; then
    a=$(awk -v o="$off" 'BEGIN{print (o<0?-o:o)}')
    [ "$a" -le "$max" ] && ok=1
  fi
  if [ "$pat" != "-" ] && ! grep -qe "$pat" $OUT; then ok=0; fi
  if [ "$ok" = 1 ]; then ok "$name (offset ${off} ms)"; else bad "$name (offset '${off}' ms, want <= $max)"; fi
}

# fail_case <name> <must-appear> <httpdate args...>
fail_case() {
  name=$1; pat=$2; shift 2
  timeout ${T:-90} $BIN -d "$@" >$OUT 2>&1
  if grep -qe "$pat" $OUT; then ok "$name"; else bad "$name (wanted '$pat')"; fi
}

# err_case <name> <must-appear> <httpdate args...>: option errors exit before
# any network use, so no server needs to be running
err_case() {
  name=$1; pat=$2; shift 2
  $BIN "$@" >$OUT 2>&1
  if grep -qe "$pat" $OUT; then ok "$name"; else bad "$name (wanted '$pat')"; fi
}

# Unit test for the history filter and jitter statistic (no network)
if cc -Wall -std=c11 -Wno-return-type -I. tests/history_test.c log.c utils.c \
     -o /tmp/httpdate_hist_test -lcurl 2>/tmp/hist_cc.err && /tmp/httpdate_hist_test; then
  ok "history/jitter unit test"
else
  bad "history/jitter unit test"; cat /tmp/hist_cc.err
fi

# Option validation: rejected combinations and bad values, with clear errors
err_case "invalid -p 0 rejected"  "precision must be between 1 and 9" -p 0 $G0
err_case "invalid -p 10 rejected" "precision must be between 1 and 9" -p 10 $G0
err_case "-a and -s mutually exclusive" "mutually exclusive" -a -s $G0
err_case "-4 and -6 mutually exclusive" "mutually exclusive" -4 -6 $G0
err_case "-D and -F mutually exclusive" "mutually exclusive" -D -F $G0
err_case "-s not valid with -D" "not valid in daemon mode" -s -D $G0
err_case "-S requires daemon mode" "only valid in daemon mode" -S $G0
err_case "too many URLs rejected" "Too many URLs" $G0 $G0 $G0 $G0 $G0 $G0 $G0 $G0 $G0
err_case "no URLs -> usage" "Usage:"
err_case "-v prints version" "httpdate version" -v

start good 8941; start good 8942; start jitter 8943; start spike 8944
start badclock 8945; start alt 8947; start baddate 8948; start nodate 8949; start huge 8950
start spike1 8951
for p in 8941 8942 8943 8944 8945 8947 8948 8949 8950 8951; do   # wait until they answer (~5 s max)
  i=0; while [ $i -lt 25 ] && ! curl -sI --max-time 1 "http://127.0.0.1:$p" >/dev/null 2>&1; do
    i=$((i+1)); sleep 0.2
  done
done

run_case "single good server"                     125 - $G0
run_case "two good servers"                       125 - $G0 $G1
run_case "three servers incl. jitter peer"         125 - $G0 $G1 $JU
run_case "jittery peer does not corrupt consensus"  125 - $AL $G0 $G1
run_case "bad clock (+5 s) as primary -> rejected"  125 "Dropping outlier" $BC $G0 $G1
run_case "bad clock as peer -> rejected"          125 "Dropping outlier" $G0 $G1 $BC
run_case "jittery primary at -p 9"               250 - -p 9 $AL $G0 $G1
run_case "jittery primary, consensus still fine" 125 - $JU $G0
run_case "jitter/spike peers handled"              125 - $G0 $SP $JU
run_case "spiked poll retried, full -p 9 kept"     125 "retrying" -d -p 9 $SP1

start hang 8946
run_case "unresponsive server skipped"           125 - $HG $G0
fail_case "all servers down -> failure" "No suitable servers available" \
  http://127.0.0.1:8999 http://127.0.0.1:8998

# Invalid Date headers are rejected per server; the good server still wins
run_case "garbage Date rejected, good server used"   125 "unknown time format" $BD $G0
run_case "missing Date rejected, good server used"   125 "no valid timestamp" $ND $G0
fail_case "all servers with invalid Date -> failure" "No suitable servers available" $BD $ND

# A clock past the sanity limit (+-1000 s) is ignored outright; -t disables
# that guard, so the huge offset is then accepted (one-shot mode never
# touches the clock, so this is safe to test)
run_case "huge clock ignored by sanity check" 125 "exceeds 1000 s" $HU $G0
fail_case "huge clock alone -> failure" "No suitable servers available" $HU
run_case "-t disables the sanity check" 2001000 - -t $HU

# Daemon mode in the foreground: first round completes, then it sleeps
T=6 run_case "daemon foreground (-F) first round" 125 - -F $G0

# A >1 s offset in daemon mode waits for a confirming round before stepping;
# the guard blocks the step itself, so this never touches the clock
T=6 run_case "daemon waits for confirming round over step threshold" 6000 \
  "waiting for a confirming round" -F $BC

# Metrics: -M writes httpdate.prom atomically; a failed poll reports NaN
MET=/tmp/httpdate_met; rm -rf $MET; mkdir $MET
timeout 90 $BIN -d -M $MET $G0 >$OUT 2>&1
if [ -f $MET/httpdate.prom ] && [ ! -f $MET/httpdate.prom.tmp ] && \
   grep -qE "^httpdate_offset_seconds -?[0-9]" $MET/httpdate.prom; then
  ok "metrics file written atomically, gauges present"
else bad "metrics file written atomically, gauges present"; fi
timeout 90 $BIN -d -M $MET http://127.0.0.1:8999 >$OUT 2>&1
if grep -q "^httpdate_offset_seconds NaN" $MET/httpdate.prom; then
  ok "failed poll reports NaN"
else bad "failed poll reports NaN"; fi

# A build without WITH_METRICS must reject -M with a clear error
if cc -Wall -std=c11 -O2 -o /tmp/httpdate_nom httpdate.c log.c utils.c -lcurl 2>/tmp/nom_cc.err; then
  /tmp/httpdate_nom -M /tmp $G0 >$OUT 2>&1
  if grep -q "metrics support not compiled in" $OUT; then
    ok "-M without WITH_METRICS gives clear error"
  else bad "-M without WITH_METRICS gives clear error"; fi
else bad "-M without WITH_METRICS gives clear error (compile failed)"; cat /tmp/nom_cc.err; fi

# NTP server smoke test; binding port 123 needs root, so skip when refused
timeout 6 $BIN -F -d -S $G0 >$OUT 2>&1
if grep -q "NTP server started" $OUT; then ok "NTP server starts (-S)"
elif grep -q "bind:" $OUT; then skip "NTP server starts (-S) [port 123 bind needs root]"
else bad "NTP server starts (-S)"; fi

echo "-----"
echo "passed: $PASS  failed: $FAIL  skipped: $SKIP"
[ "$FAIL" = 0 ]
