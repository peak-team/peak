"""Check that constructor fork allows pending physical detach to resume."""

import csv
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def get_target(path):
    with path.open(newline="", encoding="utf-8") as stream:
        return next(row for row in csv.DictReader(stream)
                    if row["function"] == "peak_fork_module_gate_target")


def main():
    library, probe, constructor = map(lambda p: str(Path(p).resolve()), sys.argv[1:])
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("PEAK_") and key not in ("LD_AUDIT", "LD_PRELOAD")}
    env.update(
        LD_PRELOAD=library,
        PEAK_TARGET="peak_fork_module_gate_target",
        PEAK_DETACH_COUNT="128",
        PEAK_HEARTBEAT_INTERVAL="0",
        PEAK_DETACH_BACKEND="signal",
        PEAK_STATSLOG_TEMPLATE="parent.csv",
    )
    with tempfile.TemporaryDirectory() as directory:
        with subprocess.Popen([probe, constructor], env=env, cwd=directory, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              start_new_session=True) as process:
            try:
                stdout, stderr = process.communicate(timeout=8)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                stdout, stderr = process.communicate()
                raise RuntimeError(f"constructor fork timed out\n{stdout}\n{stderr}") from None
            if process.returncode != 0:
                raise RuntimeError(f"probe status {process.returncode}\n{stdout}\n{stderr}")

        root = Path(directory)
        parent = get_target(root / "parent.csv")
        child, = root.rglob("fork-*.csv")
        assert parent["count"] == "1024", parent
        assert parent["ever_detached"] == "1", parent
        assert get_target(child)["count"] == "1", child


if __name__ == "__main__":
    main()
