"""Compare identical fork/wait workloads with and without the PEAK preload.

The process emits monotonic work and wait bounds, checked independently of
its PEAK reports. JSON retains phase times, local report counts and physical
trace events for every process. Run on otherwise idle CPUs for comparisons.
"""

import argparse
import csv
import json
import os
from pathlib import Path
import re
import signal
import statistics
import subprocess
import tempfile
import time


TARGET = "fork_wait_budget_target"
BAD_OUTPUT = re.compile(
    r"\bfatal\b|not proven safe|leaving listener state alive|"
    r"Gum .* failed|tracked thread snapshot exceeded|thread id .* exceeds|"
    r"detach helper shutdown failed|timed out draining pending target hook|"
    r"abandoning .* (detach|reattach)|retry-abandoned|segmentation fault",
    re.IGNORECASE,
)
CASE = {
    "hot-parent": ("serial", 20_000_000, 30_000_000, 1),
    "serial": ("serial", 20_000_000, 3_000_000, 12),
    "parallel": ("parallel", 20_000_000, 15_000_000, 8),
    "nested": ("nested", 20_000_000, 10_000_000, 6),
    "cold-parent": ("serial", 1, 30_000_000, 1),
    "cold-parent-long": ("serial", 1, 500_000_000, 1),
}


def call(executable, args, folder, library, parameters, timeout=45):
    env = {key: val for key, val in os.environ.items()
           if not key.startswith("PEAK_") and key not in ("LD_PRELOAD", "LD_AUDIT")}
    if library:
        env.update(
            LD_PRELOAD=str(library),
            PEAK_TARGET=TARGET,
            PEAK_ENABLE_GLOBAL_HEARTBEAT="1",
            PEAK_ENABLE_PER_TARGET_HEARTBEAT="0",
            PEAK_ENABLE_REATTACH="1",
            PEAK_GLOBAL_OVERHEAD_RATIO="0.10",
            PEAK_HEARTBEAT_INTERVAL="0.1",
            PEAK_COST="100",
            PEAK_DETACH_BACKEND="signal",
            PEAK_VERBOSITY="info",
            PEAK_TEXT_OUTPUT="1",
            PEAK_STATSLOG_TEMPLATE=str(folder / "parent-{pid}.csv"),
            PEAK_DETACH_TRACE_PATH=str(folder / "control.trace"),
        )
        env.update(parameters)

    started = time.monotonic()
    with subprocess.Popen([executable, *map(str, args)], cwd=folder, env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          start_new_session=True, text=True) as process:
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except (subprocess.TimeoutExpired, KeyboardInterrupt):
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            finally:
                stdout, stderr = process.communicate()
                (folder / "stdout.txt").write_text(stdout)
                (folder / "stderr.txt").write_text(stderr)
            raise
    wall = time.monotonic() - started
    (folder / "stdout.txt").write_text(stdout)
    (folder / "stderr.txt").write_text(stderr)
    if process.returncode != 0:
        raise RuntimeError(f"{folder}: workload returned {process.returncode}")
    if match := BAD_OUTPUT.search(stderr):
        raise RuntimeError(f"{folder}: unhealthy diagnostic {match.group()!r}")
    result = {"wall_s": wall, "processes": inspect(folder, process.pid, args, stdout, library)}
    if library and env["PEAK_VERBOSITY"] in ("info", "debug") and env["PEAK_TEXT_OUTPUT"] == "1":
        # Every child has exited before the root process prints its report.
        accounting = re.findall(
            r"^\[peak\] local profile\+control overhead: profile_seconds=(\S+)"
            r" control_seconds=(\S+) profile_ratio=\S+ control_ratio=\S+ ratio=(\S+)",
            stderr, re.MULTILINE,
        )
        if accounting:
            profile, control, ratio = map(float, accounting[-1])
            result["parent_accounting"] = {
                "profile_s": profile, "control_s": control, "ratio": ratio}
    return result


def inspect(folder, root_pid, args, stdout, library):
    mode, parent_calls, child_calls, child_count = args[:4]
    processes = {}
    for line in stdout.splitlines():
        pid, ppid, depth, calls, begin, end_work, end_wait = line.split()
        pid, ppid, depth, calls = map(int, (pid, ppid, depth, calls))
        begin, end_work, end_wait = map(float, (begin, end_work, end_wait))
        assert pid not in processes and begin <= end_work <= end_wait, line
        processes[pid] = {
            "parent": ppid, "depth": depth, "calls": calls, "start": begin,
            "end_work": end_work, "end_wait": end_wait,
            "work_s": end_work - begin, "wait_s": end_wait - end_work,
        }

    assert len(processes) == child_count + 1, processes
    root = processes[root_pid]
    assert (root["parent"], root["depth"], root["calls"]) == (0, 0, parent_calls)
    for pid, row in processes.items():
        if pid != root_pid:
            parent = processes[row["parent"]]
            assert row["depth"] == parent["depth"] + 1 and row["calls"] == child_calls
            assert parent["end_work"] <= row["start"] <= row["end_wait"] <= parent["end_wait"]
            if mode != "nested":
                assert row["depth"] == 1

        if not library:
            continue
        if pid == root_pid:
            reports = [folder / f"parent-{pid}.csv"]
            trace = folder / "control.trace"
        else:
            reports = list(folder.rglob(f"fork-{row['parent']}-{pid}-*.csv"))
            trace = folder / f"control.trace.{pid}"
        report, = reports
        with report.open(newline="") as stream:
            report_rows = list(csv.DictReader(stream))
        target = next((r for r in report_rows if r["function"] == TARGET), None)
        row["profiled_calls"] = int(target["count"]) if target else 0
        row["profile_overhead_s"] = float(target["overhead_s"]) if target else 0
        assert 0 < row["profiled_calls"] <= row["calls"], (pid, row)
        assert all(r["dropped_calls"] == r["dropped_threads"] == "0" for r in report_rows)
        links = {Path(r["function"].split("=", 1)[1]).name for r in report_rows
                 if r["function"].startswith("PEAK_FORK_CHILD_REPORT=")}
        assert links == {p.name for p in folder.rglob(f"fork-{pid}-*.csv")}
        with trace.open(newline="") if trace.exists() else open(os.devnull) as stream:
            row["physical"] = [
                {"time": float(r[0]), "operation": r[3], "calls": int(r[18]),
                 "source": r[17], "requested_global_ratio": float(r[20]),
                 "observation_s": float(r[21])}
                for r in csv.reader(stream)
                if r[2] == TARGET and r[3] in ("detach", "reattach")
                and r[4:7] == ["success", "1", "safe"]
            ]
    return processes


def compile_probe(folder):
    executable = folder / "fork_wait_budget"
    source = Path(__file__).with_name("fork_wait_budget.c")
    subprocess.run(["cc", "-O2", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-rdynamic", str(source), "-o", str(executable)], check=True, timeout=20)
    return executable


def check_debit(executable, library, folder):
    """The same 500 child calls fit the initial budget only for a cold parent."""
    parameters = {
        "PEAK_HEARTBEAT_INTERVAL": "0.4",
        "PEAK_HB_MIN_US": "10000",
        "PEAK_HB_MAX_US": "400000",
        "PEAK_ENABLE_REATTACH": "0",
    }
    for label, parent_calls in (("cold", 1), ("hot", 250_000)):
        run_folder = folder / label
        run_folder.mkdir()
        # Idle after making the calls so the first child heartbeat sees the
        # same count in both arms. The parent is still on its first interval.
        result = call(executable, ("serial", parent_calls, 500, 1, 60),
                      run_folder, library, parameters, timeout=4)
        root, = (row for row in result["processes"].values() if row["depth"] == 0)
        child, = (row for row in result["processes"].values() if row["depth"] == 1)
        assert root["profiled_calls"] == parent_calls and not root["physical"], root
        assert child["profiled_calls"] == 500, child
        if label == "cold":
            assert not child["physical"], child
        else:
            assert len(child["physical"]) == 1, child
            event, = child["physical"]
            assert (event["operation"], event["source"], event["calls"]) == (
                "detach", "global-heartbeat", 500), event
            # A positive local cost below the 10% target could trigger this
            # observation only with a smaller lifetime budget.
            assert 0 < event["requested_global_ratio"] < 0.10, event
            assert 0.010 <= event["observation_s"] < 0.060, event
        (run_folder / "result.json").write_text(json.dumps(result, indent=2))
    print("fork child budget decision: cold parent attached, hot parent detached")


def scaled_case(name, scale):
    mode, parent_calls, child_calls, child_count = CASE[name]
    if parent_calls > 1:
        parent_calls *= scale
    if name != "cold-parent-long":
        child_calls *= scale
    if max(parent_calls, child_calls) >= 2 ** 64:
        raise ValueError("scaled call count exceeds uint64_t")
    return mode, parent_calls, child_calls, child_count


def benchmark(executable, library, folder, options):
    params = dict(item.split("=", 1) for item in options.env)

    for name in options.case or CASE:
        args = scaled_case(name, options.scale)
        results = {"native": [], "peak": []}
        for i in range(options.repeat):
            for arm in ("native", "peak") if i % 2 == 0 else ("peak", "native"):
                run_folder = folder / f"{name}-{i}-{arm}"
                run_folder.mkdir()
                results[arm].append(call(executable, args, run_folder,
                                         library if arm == "peak" else None, params))
        report = {}
        for metric in ("wall_s", "work_s", "wait_s"):
            def sample(run):
                if metric == "wall_s":
                    return run[metric]
                return next(row[metric] for row in run["processes"].values() if row["depth"] == 0)
            baseline, peak = (statistics.median(sample(run) for run in results[arm])
                              for arm in ("native", "peak"))
            report[metric] = [baseline, peak, (peak / baseline - 1) * 100 if baseline else None]
        counts = [run["parent_accounting"]["ratio"] for run in results["peak"]
                  if "parent_accounting" in run]
        if counts:
            report["parent_reported_ratio_median"] = statistics.median(counts)
        print(name, json.dumps(report), flush=True)
        (folder / f"{name}.json").write_text(json.dumps({"summary": report, "runs": results}, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--executable", type=Path, help="use an existing compiled probe")
    parser.add_argument("--case", choices=CASE, action="append")
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--scale", type=int, default=1,
                        help="multiply calls except cold parent and fixed 500M-call control")
    parser.add_argument("--check-debit", action="store_true", help="check the initial child decision")
    parser.add_argument("--env", action="append", default=[], metavar="KEY=VALUE")
    options = parser.parse_args()
    if options.repeat < 1 or options.scale < 1:
        parser.error("--repeat and --scale must be positive")
    if not options.check_debit and options.output is None:
        parser.error("--output is required for benchmarks")
    if options.check_debit and (options.env or options.case or options.scale != 1):
        parser.error("--check-debit requires the fixed test configuration")

    def run(folder):
        executable = options.executable.resolve() if options.executable else compile_probe(folder)
        if options.check_debit:
            check_debit(executable, options.library.resolve(), folder)
        else:
            benchmark(executable, options.library.resolve(), folder, options)

    if options.output is not None:
        folder = options.output.resolve()
        folder.mkdir()
        run(folder)
    else:
        with tempfile.TemporaryDirectory(prefix="peak-fork-budget-") as folder:
            run(Path(folder))


if __name__ == "__main__":
    main()
