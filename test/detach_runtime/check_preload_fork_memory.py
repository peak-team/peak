"""Verify forked CPU workers cannot write to the parent's allocation log."""

import csv
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def read_rows(file):
    with file.open(newline="", encoding="utf-8") as stream:
        return list(csv.DictReader(stream))


def main():
    library, executable = map(lambda path: str(Path(path).resolve()), sys.argv[1:])
    env = {
        key: value for key, value in os.environ.items()
        if not key.startswith("PEAK_") and key not in ("LD_AUDIT", "LD_PRELOAD")
    }
    env.update(
        LD_PRELOAD=library,
        PEAK_TARGET="peak_fork_memory_target",
        PEAK_STATSLOG_TEMPLATE="cpu.csv",
        PEAK_MEMORY_PROFILE="1",
        PEAK_MEMORY_TRACK_ALL="1",
        PEAK_MEMLOG_TEMPLATE="memory.csv",
        PEAK_MEMLOG_CHUNK_EVENTS="4096",
        PEAK_HEARTBEAT_INTERVAL="0",
    )

    with tempfile.TemporaryDirectory() as output:
        root = Path(output)
        with subprocess.Popen([executable], cwd=root, env=env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              start_new_session=True) as process:
            try:
                stdout, stderr = process.communicate(timeout=8)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.communicate()
                raise

        assert process.returncode == 0, (stdout, stderr)
        root_rows = read_rows(root / "cpu.csv")
        child_report, = root.glob(".peak-forks-*/fork-*.csv")
        for rows, count in ((root_rows, "1"), (read_rows(child_report), "10")):
            target, = (row for row in rows if row["function"] == "peak_fork_memory_target")
            assert target["count"] == count, target
        memory_rows = read_rows(root / "memory.csv")
        deltas = [int(row["delta"]) for row in memory_rows]
        assert deltas.count(41017) == deltas.count(-41017) == 16, deltas
        assert all(int(row["tid"]) == process.pid for row in memory_rows
                   if abs(int(row["delta"])) in (41017, 53021)), memory_rows
        assert all(abs(delta) != 53021 for delta in deltas), deltas


if __name__ == "__main__":
    main()
