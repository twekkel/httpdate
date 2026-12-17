#!/bin/sh
# Local test suite for httpdate: synthetic servers on 127.0.0.1 only,
# no external network needed. Run with: make check
set -u
cd "$(dirname "$0")/.."

BIN=./httpdate
OUT=/tmp/httpdate_test.out
PIDS=""
PASS=0; FAIL=0

# One fixed port per server role (see noise_server.py): two good, jitter,
# spike, badclock (+5 s), hang, alt (alternating delay)
G0=http://127.0.0.1:8941; G1=http://127.0.0.1:8942; JU=http://127.0.0.1:8943
SP=http://127.0.0.1:8944; BC=http://127.0.0.1:8945; HG=http://127.0.0.1:8946
AL=http://127.0.0.1:8947

cleanup() { for p in $PIDS; do kill "$p" 2>/dev/null; done; }
trap cleanup EXIT
start() { python3 tests/noise_server.py "$1" "$2" & PIDS="$PIDS $!"; }

ok()  { PASS=$((PASS+1)); echo "ok   - $1"; }
bad() { FAIL=$((FAIL+1)); echo "FAIL - $1"; tail -8 $OUT | sed 's/^/       /'; }

# run_case <name> <max-abs-offset-ms> <must-appear|-> <httpdate args...>
run_case() {
  name=$1; max=$2; pat=$3; shift 3
  timeout 90 $BIN -d "$@" >$OUT 2>&1
  off=$(sed -n 's/^Offset: \(-\?[0-9][0-9]*\) ms$/\1/p' $OUT | tail -1)
  ok=0
  if [ -n "$off" ]; then
    a=$(awk -v o="$off" 'BEGIN{print (o<0?-o:o)}')
    [ "$a" -le "$max" ] && ok=1
  fi
  if [ "$pat" != "-" ] && ! grep -q "$pat" $OUT; then ok=0; fi
  if [ "$ok" = 1 ]; then ok "$name (offset ${off} ms)"; else bad "$name (offset '${off}' ms, want <= $max)"; fi
}

# fail_case <name> <must-appear> <httpdate args...>
fail_case() {
  name=$1; pat=$2; shift 2
  timeout 90 $BIN -d "$@" >$OUT 2>&1
  if grep -q "$pat" $OUT; then ok "$name"; else bad "$name (wanted '$pat')"; fi
}

# Unit test for the history filter and jitter statistic (no network)
if cc -Wall -std=c11 -Wno-return-type -I. tests/history_test.c log.c utils.c \
     -o /tmp/httpdate_hist_test -lcurl 2>/tmp/hist_cc.err && /tmp/httpdate_hist_test; then
  ok "history/jitter unit test"
else
  bad "history/jitter unit test"; cat /tmp/hist_cc.err
fi

start good 8941; start good 8942; start jitter 8943; start spike 8944
start badclock 8945; start alt 8947
for p in 8941 8942 8943 8944 8945 8947; do   # wait until they answer (~5 s max)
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

start hang 8946
run_case "unresponsive server skipped"           125 - $HG $G0
fail_case "all servers down -> failure" "No suitable servers available" \
  http://127.0.0.1:8999 http://127.0.0.1:8998

echo "-----"
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" = 0 ]
