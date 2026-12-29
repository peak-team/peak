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
DIRECTORY_KEY = "PEAK_FORK_REPORT_DIRECTORY="
CHILD_REPORT_KEY = "PEAK_FORK_CHILD_REPORT="


def check_case(library, executable, mode):
    direct_children = {"churn": ("churn_child_pid", 8, 2),
                       "earlier-prepare": ("earlier_child_pid", 1, 2)}
    normal_exit = mode != "raw-exit"
    heartbeat = mode in ("warm", "parallel-warm")
    full_timing = mode == "timing" or mode in direct_children
    timing = heartbeat or full_timing
    env = {name: value for name, value in os.environ.items()
           if not name.startswith("PEAK_")}
    env.update(LD_PRELOAD=library, PEAK_TARGET=f"{WAIT_TARGET},{FORK_TARGET}",
               PEAK_HEARTBEAT_INTERVAL="0" if full_timing else "0.01")
    if timing:
        env["PEAK_FORK_HEARTBEAT"] = "1"
    if heartbeat:
        env["PEAK_STATSLOG_TEMPLATE"] = "nested/fixed.csv"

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

        parent_reports = (list(root.glob("nested/fixed.csv")) if heartbeat else
                          list(root.glob("peak_statslog*.csv")))
        if len(parent_reports) != 1:
            raise SystemExit(f"expected one owner report, got {parent_reports}")
        with parent_reports[0].open(newline="") as stream:
            rows = list(csv.DictReader(stream))
        counts = [(row["function"], int(row["count"])) for row in rows
                  if row["function"] in (WAIT_TARGET, FORK_TARGET)]
        expected_parent = {WAIT_TARGET: 4 if mode == "earlier-prepare" else 2}
        if mode not in direct_children and not mode.startswith("parallel-"):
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
        reports = list(paths[0].glob("*.csv"))
        linked_reports = [Path(row["function"][len(CHILD_REPORT_KEY):]) for row in rows
                          if row["function"].startswith(CHILD_REPORT_KEY)]
        if sorted(linked_reports) != sorted(reports):
            raise SystemExit(f"parent report lists {linked_reports}, expected {reports}")
        if len(reports) != len(expected_processes):
            raise SystemExit(f"expected {len(expected_processes)} separate fork reports, got {reports}")
        for pid, (parent_pid, expected_counts) in expected_processes.items():
            matches = list(paths[0].glob(f"fork-{parent_pid}-{pid}-*.csv"))
            if len(matches) != 1:
                raise SystemExit(f"expected a fork report for {parent_pid} -> {pid}, got {matches}")
            with matches[0].open(newline="") as stream:
                rows = list(csv.DictReader(stream))
            counts = [(row["function"], int(row["count"])) for row in rows]
            if sorted(counts) != sorted(expected_counts.items()):
                raise SystemExit(f"incorrect fork counters for {pid}: {counts}, expected {expected_counts}")
            for row in rows:
                if (int(row["fork_parent_pid"]), int(row["pid"])) != (parent_pid, pid):
                    raise SystemExit(f"wrong fork identity in {row}")
                count, timed = int(row["count"]), int(row["timed_calls"])
                timed_ns = int(row["timed_total_ns"])
                ticks, status = int(row["heartbeat_ticks"]), int(row["heartbeat_status"])
                if (timed != 0) != (timed_ns > 0):
                    raise SystemExit(f"inconsistent timed call count and duration in {row}")
                if heartbeat:
                    if not (status == 1 and 0 <= timed <= count):
                        raise SystemExit(f"fork heartbeat or timing failed in {row}")
                    if pid == child and ticks < 1:
                        raise SystemExit(f"fork heartbeat did not tick during child compute: {row}")
                elif ticks != 0 or status != 0 or timed != (count if timing else 0):
                    raise SystemExit(f"unexpected timing or heartbeat in {mode} mode: {row}")


def main():
    library, executable = (str(Path(path).resolve()) for path in sys.argv[1:])
    failures = []
    for mode in ("timing", "warm", "parallel-count", "parallel-warm", "raw-exit", "churn",
                 "earlier-prepare"):
        print(f"Checking fork probe mode: {mode}", flush=True)
        try:
            check_case(library, executable, mode)
        except (SystemExit, subprocess.TimeoutExpired) as err:
            failures.append(mode)
            print(f"{mode}: {err}", file=sys.stderr, flush=True)
    if failures:
        raise SystemExit(f"Fork probe failed modes: {', '.join(failures)}")


if __name__ == "__main__":
    main()
