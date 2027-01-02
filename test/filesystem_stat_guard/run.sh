#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/peak-statfs-regression.XXXXXX")
cleanup() {
  status=$?
  if ((status==0)); then rm -rf "$build"; else printf 'failed regression artifacts retained: %s\n' "$build" >&2; fi
}
trap cleanup EXIT
raw_syscall=()
case $("${CC:-cc}" -dumpmachine) in
    aarch64*|arm64*) raw_syscall+=("$root/cmake/peak-gum/peak_aarch64_raw_syscall.S") ;;
esac
"${CC:-cc}" -shared -fPIC -std=gnu11 -Wall -Wextra -Werror "$root/test/filesystem_stat_guard/proxy.c" -o "$build/libproxy.so"
"${CC:-cc}" -shared -fPIC -std=gnu11 -Wall -Wextra -Werror -O3 -fexceptions -DPEAK_FILESYSTEM_STAT_GUARD_TESTING -Dclock_gettime=peak_guard_test_clock_gettime -Dsched_yield=peak_guard_test_sched_yield -I"$root/include" "$root/src/filesystem_stat_guard.c" "${raw_syscall[@]}" -ldl -pthread -o "$build/libguard.so"
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -I"$root/include" "$root/test/filesystem_stat_guard/test_guard.c" -L"$build" -lguard -lproxy -pthread -Wl,-rpath,"$build" -o "$build/test"
timeout --kill-after=2s 15s "$build/test"
for scenario in wait-nonlocal nonlocal-cancel nonlocal-async async-admission mask-denied-cold mask-denied-warm mask-readback-cold mask-readback-warm; do
  timeout --kill-after=2s 5s "$build/test" "$scenario"
done

"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -DREVIEW_FIXED -I"$root/include" "$root/test/filesystem_stat_guard/test_review.c" -L"$build" -lguard -lproxy -pthread -Wl,-rpath,"$build" -o "$build/test-review"
for scenario in cold cold-warm-before cold-warm-after four five deep nested-fork nested-cancel nested-abandon; do
  timeout --kill-after=2s 5s "$build/test-review" "$scenario"
done

# Wrap only the guard's dlsym calls to synchronize a cold lookup with a
# constructor holding the loader lock. Both queries still use the real guard.
loader_fixture="$root/test/filesystem_stat_guard"
"${CC:-cc}" -shared -fPIC -std=gnu11 -Wall -Wextra -Werror -fexceptions -I"$root/include" \
  "$root/src/filesystem_stat_guard.c" "${raw_syscall[@]}" "$loader_fixture/loader_reentry_lookup.c" \
  -Wl,--wrap=dlsym -ldl -pthread -o "$build/libguard-loader.so"
"${CC:-cc}" -shared -fPIC -std=gnu11 -Wall -Wextra -Werror \
  "$loader_fixture/loader_reentry_constructor.c" -o "$build/libconstructor.so"
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -rdynamic "$loader_fixture/test_loader_reentry.c" \
  -L"$build" -lguard-loader -ldl -pthread -Wl,-rpath,"$build" -o "$build/test-loader-reentry"
timeout --kill-after=2s 5s "$build/test-loader-reentry" "$build/libconstructor.so"
