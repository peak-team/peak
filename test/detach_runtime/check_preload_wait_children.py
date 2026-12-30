"""Check wait-all behavior and independent reports for fork descendants."""

import csv
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile


WAIT_TARGET = "peak_preload_wait_target"
FORK_TARGET = "peak_preload_fork_target"
LIVE_TARGET = "peak_preload_exit_worker_target"
DIRECTORY_KEY = "PEAK_FORK_REPORT_DIRECTORY="
CHILD_REPORT_KEY = "PEAK_FORK_CHILD_REPORT="
LIVE_WORKER_MODES = ("live-worker-exit", "live-worker-in-flight", "live-worker-returning")


def check_worker_timing(row, mode):
    total, exclusive, call_min, call_max, thread_min, thread_max = (
        float(row[column]) for column in ("total_s", "exclusive_s", "call_min_s",
                                         "call_max_s", "thread_min_s", "thread_max_s")
    )
    # The live worker completes 10 and 30 ms calls. The exiting and
    # retired threads each complete a 20 ms call. When present, a fifth
    # call is counted on entry and only the racing worker can finish it.
    if not (total >= 0.079 and 0.079 <= exclusive <= total + 1e-6 and
            0.029 <= call_max <= thread_max + 1e-6 and thread_max >= 0.039 and
            thread_min >= 0.019 and total - thread_min - thread_max >= 0.019):
        raise SystemExit(f"missing completed worker timing in {mode}: {row}")
    if mode != "live-worker-returning" and not (
        0.009 <= call_min <= thread_min + 1e-6 and abs(total - exclusive) < 1e-6
    ):
        raise SystemExit(f"unexpected timing for the four completed calls: {row}")


def check_case(library, executable, mode, *, max_threads=64, fail_signal_init=False):
    direct_children = {"churn": ("churn_child_pid", 8, 2),
                       "earlier-prepare": ("earlier_child_pid", 1, 2)}
    thread_exit_cases = {"thread-return": {WAIT_TARGET: 2},
                         "thread-pthread-exit": {WAIT_TARGET: 3, LIVE_TARGET: 1},
                         "thread-destructor-second": {WAIT_TARGET: 3},
                         "thread-destructor-final": {WAIT_TARGET: 1},
                         "early-destructor-second": {WAIT_TARGET: 3},
                         "early-destructor-final": {WAIT_TARGET: 1}}
    normal_exit = mode not in ("raw-exit", "signal-exit", "signal-exit-stalled-report",
                               *LIVE_WORKER_MODES)
    heartbeat = mode in ("warm", "parallel-warm")
    full_timing = (mode in ("timing", "thread-destructor-second", "early-destructor-second") or
                   mode in direct_children)
    env = {name: value for name, value in os.environ.items()
           if not name.startswith("PEAK_") and name not in ("LD_AUDIT", "LD_PRELOAD")}
    # This fixture checks exact counts. The separate controller fixture
    # exercises physical transitions under an ordinary overhead budget.
    env.update(
        LD_PRELOAD=library,
        PEAK_TARGET=f"{WAIT_TARGET},{FORK_TARGET}",
        PEAK_MAX_NUM_THREADS=str(max_threads),
        PEAK_ENABLE_GLOBAL_HEARTBEAT="1",
        PEAK_ENABLE_PER_TARGET_HEARTBEAT="1",
        PEAK_OVERHEAD_RATIO="100",
        PEAK_GLOBAL_OVERHEAD_RATIO="100",
        PEAK_COST="100",
        PEAK_HEARTBEAT_INTERVAL="0" if full_timing else "0.01",
    )
    if mode in (*LIVE_WORKER_MODES, "thread-pthread-exit"):
        env["PEAK_TARGET"] += f",{LIVE_TARGET}"
    if mode == "signal-exit-stalled-report":
        env["PEAK_OUTPUT_ALLOW_OVERWRITE"] = "1"
    if heartbeat:
        env["PEAK_STATSLOG_TEMPLATE"] = "nested/fixed.csv"
    if fail_signal_init:
        # Leave helper selection implicit. A valid executable is installed
        # beside the library in the build tree.
        helper = Path(library).with_name("peak_detach_helper")
        if not os.access(helper, os.X_OK):
            raise SystemExit(f"expected executable default helper at {helper}")
        env.update(PEAK_DETACH_SIGNAL="invalid", PEAK_TEST_PTRACE_SCOPE="0")

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        with subprocess.Popen([executable, mode], env=env, cwd=root, stdout=subprocess.PIPE,
                              text=True, start_new_session=True) as process:
            try:
                output, _ = process.communicate(timeout=6)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.communicate()
                raise
        if process.returncode != 0:
            raise SystemExit(
                f"{mode}: preloaded wait probe exited with status {process.returncode}\n{output}"
            )
        if fail_signal_init:
            # This case exercises ECHILD. Startup can refuse to install
            # the hooks if another thread needs to be stopped safely.
            return

        parent_reports = (list(root.glob("nested/fixed.csv")) if heartbeat else
                          list(root.glob("peak_statslog*.csv")))
        if len(parent_reports) != 1:
            raise SystemExit(f"expected one owner report, got {parent_reports}")
        with parent_reports[0].open(newline="") as stream:
            rows = list(csv.DictReader(stream))
        counts = [(row["function"], int(row["count"])) for row in rows
                  if row["function"] in (WAIT_TARGET, FORK_TARGET)]
        expected_parent = {WAIT_TARGET: 4 if mode == "earlier-prepare" else 2}
        if mode in thread_exit_cases:
            expected_parent = {WAIT_TARGET: 1}
        if mode == "churn":
            completed, = re.findall(r"^churn_completed ([0-9]+)$", output, re.MULTILINE)
            expected_parent[WAIT_TARGET] += int(completed)
        if mode not in direct_children and mode not in thread_exit_cases and not mode.startswith("parallel-"):
            expected_parent[FORK_TARGET] = 1 if normal_exit else 2
        if sorted(counts) != sorted(expected_parent.items()):
            raise SystemExit(f"expected parent calls {expected_parent}, got {counts}")
        paths = [Path(row["function"][len(DIRECTORY_KEY):]) for row in rows
                 if row["function"].startswith(DIRECTORY_KEY)]
        if len(paths) != 1 or paths[0].parent != parent_reports[0].parent:
            raise SystemExit(f"parent report does not identify its fork CSV directory: {paths}")

        child = None
        if mode in direct_children:
            key, number, calls = direct_children[mode]
            children = re.findall(rf"^{key} ([0-9]+)$", output, re.MULTILINE)
            if len(children) != number or len(set(children)) != number:
                raise SystemExit(f"expected {number} distinct {key} values, got {children}")
            expected_processes = {int(pid): (process.pid, {WAIT_TARGET: calls}) for pid in children}
        elif mode in thread_exit_cases:
            children = re.findall(r"^thread_child_pid ([0-9]+)$", output, re.MULTILINE)
            if len(children) != 1:
                raise SystemExit(f"expected one thread_child_pid value, got {children}")
            expected_processes = {
                int(children[0]): (process.pid, thread_exit_cases[mode])
            }
        else:
            fields = {}
            keys = (("child_pid", "grandchild_pid", "child_calls") if normal_exit else
                    ("child_pid", "second_child_pid"))
            for key in keys:
                values = re.findall(rf"^{key} ([0-9]+)$", output, re.MULTILINE)
                if len(values) != 1:
                    raise SystemExit(f"expected one {key} from the probe, got {values}")
                fields[key] = int(values[0])
            child = fields["child_pid"]
            if normal_exit:
                expected_processes = {
                    child: (process.pid, {WAIT_TARGET: fields["child_calls"] + 2, FORK_TARGET: 1}),
                    fields["grandchild_pid"]: (child, {WAIT_TARGET: 3}),
                }
            else:
                expected_processes = {
                    child: (process.pid, {WAIT_TARGET: 2}),
                    fields["second_child_pid"]: (process.pid, {WAIT_TARGET: 2}),
                }
                if mode in LIVE_WORKER_MODES:
                    expected_processes[child][1][LIVE_TARGET] = 4 if mode == "live-worker-exit" else 5
        if mode == "signal-exit-stalled-report":
            if "report_writer_reached_stdio_lock" not in output.splitlines():
                raise SystemExit("controller never attempted to publish the report")
            del expected_processes[child]
        reports = list(paths[0].glob("*.csv"))
        linked_reports = [Path(row["function"][len(CHILD_REPORT_KEY):]) for row in rows
                          if row["function"].startswith(CHILD_REPORT_KEY)]
        if sorted(linked_reports) != sorted(paths[0].glob(f"fork-{process.pid}-*.csv")):
            raise SystemExit(f"parent report lists {linked_reports}, expected {reports}")
        if len(reports) != len(expected_processes):
            raise SystemExit(f"expected {len(expected_processes)} separate fork reports, got {reports}")
        for pid, (parent_pid, expected_counts) in expected_processes.items():
            matches = list(paths[0].glob(f"fork-{parent_pid}-{pid}-*.csv"))
            if len(matches) != 1:
                raise SystemExit(f"expected a fork report for {parent_pid} -> {pid}, got {matches}")
            with matches[0].open(newline="") as stream:
                rows = list(csv.DictReader(stream))
            if pid == child and mode in ("live-worker-exit", "live-worker-in-flight"):
                partial = [row["capability_partial"] for row in rows
                           if row["function"] == "PEAK_CAPABILITY_cpu-target"]
                if partial != ["1" if mode == "live-worker-in-flight" else "0"]:
                    raise SystemExit(f"{mode}: incorrect CPU timing partial marker: {partial}")
            descendants = [Path(r["function"][len(CHILD_REPORT_KEY):]) for r in rows
                           if r["function"].startswith(CHILD_REPORT_KEY)]
            if sorted(descendants) != sorted(paths[0].glob(f"fork-{pid}-*.csv")):
                raise SystemExit(f"wrong descendants for {pid}: {descendants}")
            checked_targets = {WAIT_TARGET, FORK_TARGET}
            if mode in (*LIVE_WORKER_MODES, "thread-pthread-exit"):
                checked_targets.add(LIVE_TARGET)
            targets = [row for row in rows if row["function"] in checked_targets]
            counts = [(row["function"], int(row["count"])) for row in targets]
            if sorted(counts) != sorted(expected_counts.items()):
                raise SystemExit(f"incorrect fork counters for {pid}: {counts}, expected {expected_counts}")
            for row in targets:
                if mode in LIVE_WORKER_MODES and row["function"] == LIVE_TARGET:
                    check_worker_timing(row, mode)
                if (row["ever_detached"], row["ever_reattached"]) != ("0", "0"):
                    raise SystemExit(f"unexpected physical transition in {mode}: {row}")
                if float(row["total_s"]) <= 0:
                    raise SystemExit(f"missing child timing in {mode}: {row}")


def main():
    library, executable = (str(Path(path).resolve()) for path in sys.argv[1:3])
    if sys.argv[3:] == ["--fail-signal-init"]:
        check_case(library, executable, "warm", fail_signal_init=True)
        return
    failures = []
    for mode in ("timing", "warm", "parallel-count", "parallel-warm", "raw-exit", "signal-exit",
                 "signal-exit-stalled-report", *LIVE_WORKER_MODES, "churn",
                 "earlier-prepare", "thread-return", "thread-pthread-exit",
                 "thread-destructor-second", "thread-destructor-final",
                 "early-destructor-second", "early-destructor-final"):
        # The parent's main thread owns the only slot in the second run.
        # The fork caller acquires its first tracking slot in the child.
        limits = (64, 1) if mode in ("thread-destructor-second", "thread-destructor-final") else (64,)
        for max_threads in limits:
            label = f"{mode} (max threads {max_threads})"
            print(f"Checking fork probe mode: {label}", flush=True)
            try:
                check_case(library, executable, mode, max_threads=max_threads)
            except (SystemExit, subprocess.TimeoutExpired) as err:
                failures.append(label)
                print(f"{label}: {err}", file=sys.stderr, flush=True)
    if failures:
        raise SystemExit(f"Fork probe failed modes: {', '.join(failures)}")


if __name__ == "__main__":
    main()
