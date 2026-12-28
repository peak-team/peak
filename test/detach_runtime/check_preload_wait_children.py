"""Check wait-all semantics and target profiling with the production preload DSO."""

import csv
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def main():
    library, executable = sys.argv[1:]
    target = "peak_preload_wait_target"
    env = {name: value for name, value in os.environ.items()
           if not name.startswith("PEAK_")}
    env.update(LD_PRELOAD=library, PEAK_TARGET=target, PEAK_HEARTBEAT_INTERVAL="0")

    with tempfile.TemporaryDirectory() as directory:
        with subprocess.Popen([executable], env=env, cwd=directory,
                              start_new_session=True) as process:
            try:
                result = process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                raise
        if result != 0:
            raise SystemExit(f"preloaded wait probe exited with status {result}")

        counts = []
        for report in Path(directory).glob("peak_statslog*.csv"):
            with report.open(newline="") as stream:
                counts.extend(row["count"] for row in csv.DictReader(stream)
                              if row["function"] == target)
        if counts != ["1"]:
            raise SystemExit(f"expected exactly one profiled {target} call, got {counts}")


if __name__ == "__main__":
    main()
