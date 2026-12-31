"""Check detach recovery and expiry while constructor fork holds the module gate."""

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


def check(library, probe, constructor, pending_age_ms, expect_detach):
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("PEAK_") and key not in ("LD_AUDIT", "LD_PRELOAD")}
    env.update(
        LD_PRELOAD=library,
        PEAK_TARGET="peak_fork_module_gate_target",
        PEAK_DETACH_COUNT="128" if expect_detach else "0",
        PEAK_HEARTBEAT_INTERVAL="0",
        PEAK_DETACH_BACKEND="signal",
        PEAK_CONTROLLER_MAX_PENDING_AGE_MS=str(pending_age_ms),
        PEAK_DETACH_TRACE_PATH="control.trace",
        PEAK_STATSLOG_TEMPLATE="parent.csv",
    )
    with tempfile.TemporaryDirectory() as directory:
        command = [probe, constructor]
        if not expect_detach:
            command.append("expire")
        with subprocess.Popen(command, env=env, cwd=directory, text=True,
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
        assert parent["ever_detached"] == str(int(expect_detach)), parent
        assert get_target(child)["count"] == "1", child
        with (root / "control.trace").open(newline="", encoding="utf-8") as stream:
            abandoned = [row for row in csv.reader(stream) if row[4] == "retry-abandoned"]
        if expect_detach:
            assert not abandoned, abandoned
        else:
            row, = abandoned
            assert row[13:17] == ["pending-expired-before-prepare", "0", "0x0", "0x0"], row


def main():
    library, probe, constructor = map(lambda p: str(Path(p).resolve()), sys.argv[1:])
    check(library, probe, constructor, 30000, True)
    check(library, probe, constructor, 100, False)


if __name__ == "__main__":
    main()
