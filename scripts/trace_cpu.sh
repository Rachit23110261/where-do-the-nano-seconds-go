#!/usr/bin/env bash
# trace_cpu.sh - who takes a CPU away from a thread, and for how long?
#
# Usage (run WHILE `make lat` is replaying):
#   scripts/trace_cpu.sh [CPU=4] [SECONDS=10] [THREAD=parse]
#
# Output:
#   1) every task that ran on the CPU: runs, mean/max time it held the CPU
#   2) the THREAD's off-CPU gaps: how long it was kicked off, and by whom
#   3) the 10 longest gaps with timestamps (to check the ~1 s period)
set -euo pipefail
CPU=${1:-4}; SECS=${2:-10}; THREAD=${3:-parse}
OUT=${OUT:-trace_cpu${CPU}.txt}
T=/sys/kernel/tracing; [[ -d $T ]] || T=/sys/kernel/debug/tracing
MASK=$(printf '%x' $((1 << CPU)))
ALL=$(printf '%x' $(( (1 << $(nproc)) - 1 )))

echo ">>> tracing CPU $CPU for ${SECS}s (thread '$THREAD') ..."
sudo sh -c "
  echo 0 > $T/tracing_on; echo > $T/trace
  echo $MASK > $T/tracing_cpumask
  echo 1 > $T/events/sched/sched_switch/enable
  echo 1 > $T/tracing_on; sleep $SECS; echo 0 > $T/tracing_on
  cat $T/trace > /tmp/.trace_cpu.$$
  echo 0 > $T/events/sched/sched_switch/enable
  echo $ALL > $T/tracing_cpumask
"
sudo cat /tmp/.trace_cpu.$$ > "$OUT"; sudo rm -f /tmp/.trace_cpu.$$
echo "    raw trace: $OUT ($(grep -c sched_switch "$OUT") switches)"

awk -v TH="$THREAD" '
/sched_switch/ {
  ts = ""
  for (i = 1; i <= NF; i++) if ($i ~ /^[0-9]+\.[0-9]+:$/) { ts = substr($i, 1, length($i) - 1); break }
  if (ts == "") next
  match($0, /prev_comm=[^ ]+/); p = substr($0, RSTART + 10, RLENGTH - 10)
  match($0, /next_comm=[^ ]+/); q = substr($0, RSTART + 10, RLENGTH - 10)
  # 1) how long did the outgoing task hold the CPU?
  if (p in on) { d = (ts - on[p]) * 1e6; n[p]++; s[p] += d; if (d > mx[p]) mx[p] = d; delete on[p] }
  on[q] = ts
  # 2) THREAD switched out: start a gap; remember who replaced it
  if (p == TH) { gap_start = ts; gap_by = q; who = q }
  else if (gap_start != "" && p != TH && q != TH && q != "swapper/" && q !~ /^swapper/) who = who "," q
  # THREAD switched back in: close the gap
  if (q == TH && gap_start != "") {
    g = (ts - gap_start) * 1e6; ng++; sg += g; if (g > mg) mg = g
    if (g > 100) big++
    gaps[ng] = sprintf("%14.6f %10.1f  %s", gap_start, g, who)
    gl[ng] = g; gap_start = ""
  }
}
END {
  printf "\n== tasks on this CPU (time each held the CPU) ==\n"
  printf "%-22s %7s %10s %10s %12s\n", "task", "runs", "mean_us", "max_us", "total_ms"
  for (t in n) printf "%-22s %7d %10.1f %10.1f %12.2f\n", t, n[t], s[t] / n[t], mx[t], s[t] / 1000 | "sort -k4 -nr"
  close("sort -k4 -nr")
  printf "\n== %s off-CPU gaps ==\n", TH
  if (ng == 0) { print "none seen - was the replay running? is THREAD name right?"; exit }
  printf "gaps=%d  mean=%.1f us  max=%.1f us  gaps>100us=%d\n", ng, sg / ng, mg, big + 0
  printf "\n== 10 longest gaps ==\n%14s %10s  %s\n", "start_s", "gap_us", "who ran instead"
  for (i = 1; i <= ng; i++) print gl[i] "\t" gaps[i] | "sort -t\"\t\" -k1 -nr | head -10 | cut -f2"
}' "$OUT"
