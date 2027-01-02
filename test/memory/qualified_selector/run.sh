#!/usr/bin/env bash
set -euo pipefail
source_dir=$(cd -- "$(dirname -- "$0")" && pwd)
agent=$(realpath "$1")
expect=${2:-correct}
case "$expect" in
    baseline|correct) ;;
    *) echo "usage: $0 /path/to/libpeak.so [baseline|correct]" >&2; exit 2 ;;
esac
run=$(mktemp -d)
if [[ ${PEAK_SELECTOR_CTEST:-0} == 1 ]]; then
    trap 'rm -rf -- "$run"' EXIT
fi
printf 'Results in %s\n' "$run"
cd -- "$run"
cxx=${CXX:-c++}
"$cxx" -g -O0 "$source_dir/probe.cpp" -ldl -o probe
"$cxx" -g -O0 -shared -fPIC -DPEAK_TEST_FOREIGN "$source_dir/alloc.cpp" -o libforeign.so

for mode in mangled basename signature shorthand short ambiguous mixed; do
    mkdir "$mode"
    extra=()
    if [[ "$mode" == ambiguous ]]; then
        extra=(-DPEAK_TEST_OVERLOAD)
    fi
    "$cxx" -g -O0 -shared -fPIC "${extra[@]}" "$source_dir/alloc.cpp" \
        -o "$mode/libselected.so"
    "$cxx" -g -O0 -shared -fPIC "$source_dir/loader.cpp" -L"$mode" \
        -lselected -Wl,-rpath,'$ORIGIN' -o "$mode/libloader.so"
    case "$mode" in
        mangled) selector="$run/$mode/libselected.so!_ZN13selector_test6targetEm" ;;
        basename) selector="libselected.so!_ZN13selector_test6targetEm" ;;
        signature) selector="$run/$mode/libselected.so!selector_test::target(unsigned  long)" ;;
        shorthand|ambiguous) selector="$run/$mode/libselected.so!selector_test::target" ;;
        short) selector=target ;;
        mixed) selector="$run/$mode/libselected.so!_ZN13selector_test6targetEm,legacy_target" ;;
    esac
    timeout 20 env PEAK_TARGET="$selector" PEAK_ENABLE_CXX_SYMBOL_SCAN=1 \
        PEAK_MEMORY_PROFILE=1 PEAK_MEMORY_TRACK_ALL=0 PEAK_HEARTBEAT_INTERVAL=0 \
        PEAK_MEMLOG_PATH="$run/$mode/memlog" \
        LD_PRELOAD="$agent:$run/$mode/libselected.so:$run/libforeign.so" \
        ./probe "$run/$mode/libselected.so" "$run/libforeign.so" \
        "$run/$mode/libloader.so" > "$mode/report.log" 2>&1
done

python3 - "$expect" <<'PY'
import collections
import csv
import pathlib
import re
import sys

expect = sys.argv[1]
failed = False
for mode in ("mangled", "basename", "signature", "shorthand", "short", "ambiguous", "mixed"):
    root = pathlib.Path(mode)
    path, = root.glob("memlog-*.csv")
    with path.open() as stream:
        counts = collections.Counter(int(row["delta"]) for row in csv.DictReader(stream))
    report = (root / "report.log").read_text()
    calls = re.search(r"(?m)^Recorded calls: (\d+)$", report)
    values = tuple((counts[n], counts[-n]) for n in (11191, 12292, 13393, 14494))
    selected = 6 if mode == "short" or (expect == "correct" and mode != "ambiguous") else 0
    foreign = 6 if mode == "short" else 0
    loader = int(selected != 0)
    legacy = 6 if mode == "mixed" else 0
    wanted = ((selected, selected), (foreign, foreign), (loader, loader),
              (legacy, legacy))
    cpu_ok = (mode == "short"
              or (mode == "ambiguous" and calls and int(calls[1]) == 0
                  and "ambiguous target selector" in report)
              or (mode != "ambiguous" and calls and int(calls[1]) == (13 if mode == "mixed" else 7)))
    print(f"{mode}: selected={values[0]} foreign={values[1]} "
          f"loader={values[2]} legacy={values[3]} cpu={calls[1] if calls else 'missing'}")
    if values != wanted or not cpu_ok:
        print(f"{mode}: expected memory={wanted} and valid CPU resolution",
              file=sys.stderr)
        failed = True
sys.exit(int(failed))
PY
