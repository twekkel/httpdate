#!/bin/sh
# Local test suite for httpdate: synthetic servers on 127.0.0.1 only,
# no external network needed. Run with: make check
set -u
cd "$(dirname "$0")/.."

BIN=./httpdate
PIDS=""
PASS=0
FAIL=0

G0=http://127.0.0.1:8941   # good
G1=http://127.0.0.1:8942   # good
JU=http://127.0.0.1:8943   # jitter 0-50 ms
SP=http://127.0.0.1:8944   # random 200-250 ms spikes
BC=http://127.0.0.1:8945   # Date shifted +5 s
HG=http://127.0.0.1:8946   # hangs, never responds
AL=http://127.0.0.1:8947   # alternating 20/240 ms, guaranteed jitter
P0=8941; P1=8942; P2=8943; P3=8944; P4=8945; P5=8946; P6=8947

cleanup() {
  for p in $PIDS; do kill "$p" 2>/dev/null; done
}
trap cleanup EXIT

start() { # start <mode> <port>
  python3 tests/noise_server.py "$1" "$2" & PIDS="$PIDS $!"
}

abs() { awk -v o="$1" 'BEGIN{print (o<0?-o:o)}'; }

offset_ms() { sed -n 's/^Offset: \(-\?[0-9][0-9]*\) ms$/\1/p' "$1" | tail -1; }

# expect <name> <max-abs-offset-ms> <outfile> [required-grep ...]
expect() {
  name=$1; max=$2; out=$3; shift 3
  off=$(offset_ms "$out"); ok=1
  [ -n "$off" ] && [ "$(abs "$off")" -le "$max" ] || ok=0
  for pat in "$@"; do
    case $pat in
      '!'*) grep -q "${pat#!}" "$out" && ok=0 ;;   # !pat: must NOT appear
      *)    grep -q "$pat" "$out" || ok=0 ;;
    esac
  done
  if [ "$ok" = 1 ]; then PASS=$((PASS+1)); echo "ok   - $name (offset ${off} ms)"
  else FAIL=$((FAIL+1)); echo "FAIL - $name (offset '${off}' ms, want |off| <= $max)"
    tail -8 "$out" | sed 's/^/       /'; fi
}

expect_fail() { # expect_fail <name> <outfile> <grep>
  if grep -q "$3" "$2"; then PASS=$((PASS+1)); echo "ok   - $1"
  else FAIL=$((FAIL+1)); echo "FAIL - $1 (wanted '$3')"; tail -8 "$2" | sed 's/^/       /'; fi
}

# Unit test for the history filter and jitter statistic (no network)
if cc -Wall -std=c11 -Wno-return-type -I. tests/history_test.c log.c utils.c \
     -o /tmp/httpdate_hist_test -lcurl 2>/tmp/hist_cc.err && /tmp/httpdate_hist_test; then
  PASS=$((PASS+1)); echo "ok   - history/jitter unit test"
else
  FAIL=$((FAIL+1)); echo "FAIL - history/jitter unit test"
  cat /tmp/hist_cc.err; /tmp/httpdate_hist_test 2>/dev/null | tail -12 | sed 's/^/       /'
fi

start good $P0; start good $P1; start jitter $P2; start spike $P3; start badclock $P4; start alt $P6

# wait until all started servers answer (or give up after ~5 s)
for p in $P0 $P1 $P2 $P3 $P4 $P6; do
  i=0
  while [ $i -lt 25 ]; do
    curl -sI --max-time 1 "http://127.0.0.1:$p" >/dev/null 2>&1 && break
    i=$((i+1)); sleep 0.2
  done
done

timeout 90 $BIN -d $G0 >/tmp/t1.out 2>&1
expect "single good server" 125 /tmp/t1.out

timeout 90 $BIN -d $G0 $G1 $JU >/tmp/t2.out 2>&1
expect "three servers incl. jitter peer" 125 /tmp/t2.out "Sanity ok" "!measuring all servers"

timeout 90 $BIN -d $G0 $G1 >/tmp/t3.out 2>&1
expect "two good servers" 125 /tmp/t3.out "Sanity ok"

timeout 90 $BIN -d $AL $G0 $G1 >/tmp/t4.out 2>&1
expect "jittery server as primary -> fallback" 125 /tmp/t4.out "measuring all servers"

timeout 90 $BIN -d $BC $G0 $G1 >/tmp/t5.out 2>&1
expect "bad clock (+5 s) as primary -> rejected" 125 /tmp/t5.out "Dropping outlier"

timeout 90 $BIN -d $G0 $G1 $BC >/tmp/t6.out 2>&1
expect "bad clock as peer -> rejected" 125 /tmp/t6.out "sanity check failed"

timeout 90 $BIN -d -p 9 $AL $G0 $G1 >/tmp/t9.out 2>&1
expect "jittery primary at -p 9, jitter floors resolution" 250 /tmp/t9.out "measuring all servers"

timeout 90 $BIN -d $JU $G0 >/tmp/t10.out 2>&1
expect "jittery server as primary, no spurious fallback" 125 /tmp/t10.out "!measuring all servers"

timeout 90 $BIN -d $G0 $SP $JU >/tmp/t11.out 2>&1
expect "jitter/spike on bracket-validated peers" 125 /tmp/t11.out

start hang $P5
timeout 90 $BIN -d $HG $G0 >/tmp/t7.out 2>&1
expect "unresponsive server skipped" 125 /tmp/t7.out

timeout 90 $BIN -d http://127.0.0.1:8999 http://127.0.0.1:8998 >/tmp/t8.out 2>&1
expect_fail "all servers down -> failure" /tmp/t8.out "No suitable servers available"

echo "-----"
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" = 0 ]
