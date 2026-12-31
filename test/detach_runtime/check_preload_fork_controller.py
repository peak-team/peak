"""Prove that a direct fork child runs the ordinary physical controller."""

import csv
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


TARGET = "peak_fork_controller_target"
CHILD_REPORT = "PEAK_FORK_CHILD_REPORT="


def report_rows(path):
    with path.open(newline="", encoding="utf-8") as stream:
        return list(csv.DictReader(stream))


def target_row(rows):
    row, = (row for row in rows if row["function"] == TARGET)
    return row


def physical_events(path):
    if not path.exists():
        return []
    with path.open(newline="", encoding="utf-8") as stream:
        return [(float(row[0]), row[3], int(row[18])) for row in csv.reader(stream)
                if row[2] == TARGET and row[3] in ("detach", "reattach")
                and row[4:7] == ["success", "1", "safe"]]


def check(root, parent, trace_path, mode, stdout):
    child, fork_start, fork_end, parent_calls = stdout.split()
    fork_start, fork_end = float(fork_start), float(fork_end)
    parent_rows = report_rows(root / f"parent-{parent}.csv")
    parent_target = target_row(parent_rows)
    parent_events = physical_events(trace_path)
    if mode == "detached":
        before_fork = [event for at, event, _ in parent_events if at <= fork_start]
        assert before_fork and before_fork[-1] == "detach", parent_events
        assert not any(fork_start < at <= fork_end for at, _, _ in parent_events), parent_events
        assert 0 < int(parent_target["count"]) <= int(parent_calls), parent_target
        assert parent_target["ever_detached"] == "1", parent_target
        assert (parent_target["ever_reattached"] == "1") == any(
            event == "reattach" for _, event, _ in parent_events), (parent_events, parent_target)
    else:
        assert (parent_target["count"], parent_target["ever_detached"],
                parent_target["ever_reattached"]) == ("1", "0", "0"), parent_target
        assert not parent_events, "unexpected parent transitions"

    links = [Path(row["function"][len(CHILD_REPORT):]) for row in parent_rows
             if row["function"].startswith(CHILD_REPORT)]
    report, = links
    assert report.name.startswith(f"fork-{parent}-{child}-"), report
    child_rows = report_rows(report)
    child_target = target_row(child_rows)
    assert (child_target["ever_detached"], child_target["ever_reattached"]) == ("1", "1"), child_target
    assert all(row["dropped_calls"] == row["dropped_threads"] == "0"
               for row in child_rows), "child had dropped calls or threads"

    events = physical_events(Path(f"{trace_path}.{child}"))
    if mode == "detached":
        # The inherited target starts unpatched in the child. The first physical
        # reattach must use a clean call count before the child's own detach.
        assert events and events[0][1:] == ("reattach", 0), events
        events = events[1:]
    assert [event for _, event, _ in events[:2]] == ["detach", "reattach"], events
    assert events[0][2] > 0, events
    # The request snapshot precedes physical reattachment. The final
    # standard report includes calls recorded after it.
    count = int(child_target["count"])
    assert any(event == "reattach" and count > calls
               for _, event, calls in events), (events, child_target)


def run_probe(library, executable, mode):
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("PEAK_") and key not in ("LD_AUDIT", "LD_PRELOAD")}
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        trace_path = root / "parent.trace"
        env.update(
            LD_PRELOAD=library,
            PEAK_TARGET=TARGET,
            PEAK_MAX_NUM_THREADS="32",
            PEAK_ENABLE_PER_TARGET_HEARTBEAT="0" if mode == "attached" else "1",
            PEAK_ENABLE_GLOBAL_HEARTBEAT="1",
            PEAK_ENABLE_REATTACH="1",
            PEAK_OVERHEAD_RATIO="0.10",
            PEAK_GLOBAL_OVERHEAD_RATIO="0.10",
            PEAK_COST="100",
            PEAK_DETACH_BACKEND="signal",
            PEAK_REATTACH_COOLDOWN_MS="250" if mode == "detached" else "100",
            PEAK_HIBERNATION_CYCLE="1",
            PEAK_HEARTBEAT_INTERVAL="0.01",
            PEAK_HB_MIN_US="10000",
            PEAK_HB_MAX_US="10000",
            PEAK_STATSLOG_TEMPLATE=str(root / "parent-{pid}.csv"),
            PEAK_DETACH_TRACE_PATH=str(trace_path),
        )
        if mode == "detached":
            env["PEAK_DETACH_COUNT"] = "128"
        with subprocess.Popen([executable, mode], cwd=root, env=env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              start_new_session=True) as process:
            try:
                stdout, stderr = process.communicate(timeout=20)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                stdout, stderr = process.communicate()
                raise RuntimeError(f"{mode} fork workload timed out\n{stdout}\n{stderr}") from None
        try:
            assert process.returncode == 0, process.returncode
            check(root, process.pid, trace_path, mode, stdout)
        except (AssertionError, OSError, KeyError, ValueError) as err:
            raise RuntimeError(
                f"{mode} fork controller evidence failed\n{stdout}\n{stderr}") from err


def main():
    library, executable = map(lambda p: str(Path(p).resolve()), sys.argv[1:])
    for mode in ("attached", "detached"):
        run_probe(library, executable, mode)


if __name__ == "__main__":
    main()
