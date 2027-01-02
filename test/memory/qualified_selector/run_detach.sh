#!/usr/bin/env bash
set -euo pipefail
source_dir=$(cd -- "$(dirname -- "$0")" && pwd)
agent=$(realpath "$1")
expected=${2:-correct}
case "$expected" in
    correct|baseline) ;;
    *) echo "usage: $0 /path/to/libpeak.so [correct|baseline]" >&2; exit 2 ;;
esac
run=$(mktemp -d)
printf 'Results in %s\n' "$run"
cd -- "$run"
cxx=${CXX:-c++}
"$cxx" -g -O0 -shared -fPIC "$source_dir/alloc.cpp" -o libselected.so
"$cxx" -g -O0 "$source_dir/detach_probe.cpp" -ldl -pthread -o probe
selector="$run/libselected.so!_ZN13selector_test6targetEm"
preload="$agent:$run/libselected.so"
if [[ "${PEAK_TEST_LATE_LOAD:-0}" == 1 ]]; then
    preload="$agent"
fi
timeout 25 env LD_PRELOAD="$preload" PEAK_TARGET="$selector" \
    PEAK_MEMORY_PROFILE=1 PEAK_MEMORY_TRACK_ALL=0 PEAK_MEMLOG_PATH="$run/memlog" \
    PEAK_DETACH_TRACE_PATH="$run/transitions.csv" PEAK_DETACH_BACKEND="${PEAK_DETACH_BACKEND:-helper}" \
    PEAK_ENABLE_REATTACH=1 PEAK_ENABLE_PER_TARGET_HEARTBEAT=1 \
    PEAK_ENABLE_GLOBAL_HEARTBEAT=1 PEAK_GLOBAL_OVERHEAD_RATIO=0.10 PEAK_DETACH_COUNT=50 \
    PEAK_COST=0.000000000001 PEAK_OVERHEAD_RATIO=0.05 \
    PEAK_HEARTBEAT_INTERVAL=0.001 PEAK_HIBERNATION_CYCLE=1 \
    PEAK_HB_MIN_US=1000 PEAK_HB_MAX_US=1000 PEAK_REATTACH_COOLDOWN_MS=200 \
    ./probe "$run/libselected.so" > report.log 2>&1

python3 - "$selector" "$expected" <<'PY'
import csv
from decimal import Decimal
from pathlib import Path
import re
import sys

selector, expected = sys.argv[1:]
with Path("transitions.csv").open() as stream:
    rows = [row for row in csv.reader(stream)
            if row[2] == selector and row[4:7] == ["success", "1", "safe"]]
transitions = [(int(Decimal(row[0]) * 10**9), row[3], int(row[18]),
                int(Decimal(row[10]) * 1000)) for row in rows]
intervals = [(a[0], b[0] - b[3]) for a, b in zip(transitions, transitions[1:])
             if a[1] == "detach" and b[1] == "reattach"]
if not intervals:
    raise SystemExit("No complete physical detach/reattach interval")
reattach_calls = [calls for _, op, calls, _ in transitions if op == "reattach"]
report = Path("report.log").read_text()
calls = re.search(r"(?m)^Recorded calls: ([0-9]+)$", report)
if not calls or int(calls[1]) <= max(reattach_calls):
    raise SystemExit("Final CPU count did not exceed the last reattach request count")

path, = Path(".").glob("memlog-*.csv")
with path.open() as stream:
    events = [(int(row["ts_ns"]), int(row["delta"])) for row in csv.DictReader(stream)
              if abs(int(row["delta"])) == 17317]
# Margin on both boundaries allows for the trace write after the physical patch.
guard_ns = 5_000_000
complete = sum(delta == 17317 and next_delta == -17317 and
               any(start + guard_ns < ts <= next_ts < end - guard_ns
                   for start, end in intervals)
               for (ts, delta), (next_ts, next_delta) in zip(events, events[1:]))
print(f"physical intervals={len(intervals)} detached allocation/free pairs={complete} "
      f"last reattach request calls={max(reattach_calls)} final calls={calls[1]}")
if (expected == "correct" and complete == 0) or (expected == "baseline" and events):
    raise SystemExit("Unexpected nested allocator attribution")
PY
