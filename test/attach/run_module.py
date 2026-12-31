"""Startup hooks retain the correct owners after both plugins close."""
import csv
import os
import platform
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import tempfile

launcher, agent, fixture, library = map(lambda arg: str(Path(arg).resolve()), sys.argv[1:])
env = {key: value for key, value in os.environ.items()
       if not key.startswith("PEAK_") and key not in ("LD_PRELOAD", "LD_AUDIT")}

with tempfile.TemporaryDirectory(prefix="peak-attach-module-") as dirname:
    root = Path(dirname)
    other = root / "other-module.so"
    shutil.copyfile(library, other)
    targets = [
        (library, "peak_attach_plugin_target"),
        (library, "peak_attach_plugin_extra"),
        (other, "peak_attach_plugin_target"),
        (library, "peak_attach_plugin_last"),
    ]
    requested = targets.copy()
    check_skipped = platform.machine() == "x86_64"
    if check_skipped:
        requested.insert(2, (other, "peak_attach_plugin_short"))
    selectors = ",".join(f"{owner}!{symbol}" for owner, symbol in requested)
    with (root / "fixture.log").open("w+") as log:
        target = subprocess.Popen([fixture, library, str(other)], env=env, stdout=subprocess.PIPE,
                                  stderr=log, stdin=subprocess.PIPE,
                                  start_new_session=True)
        try:
            assert select.select([target.stdout], [], [], 5)[0], "fixture startup timed out"
            assert target.stdout.readline() == b"ready\n", target.poll()
            cli = subprocess.Popen(
                [launcher, str(target.pid), "--agent", agent, "--target",
                 selectors, "--output", str(root / "profile")],
                env={**env, "PEAK_HEARTBEAT_INTERVAL": "0"}, stdout=log, stderr=log,
                start_new_session=True,
            )
            try:
                assert cli.wait(timeout=20) == 0
            finally:
                if cli.poll() is None:
                    os.killpg(cli.pid, signal.SIGTERM)
                    try:
                        cli.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        os.killpg(cli.pid, signal.SIGKILL)
                        cli.wait(timeout=5)
            if check_skipped:
                log.seek(0)
                assert "4 installed, 0 pending, 1 skipped" in log.read()
            target.stdin.write(b"Q")
            target.stdin.flush()
            assert target.wait(timeout=10) == 0
            report, = root.glob("profile*.csv")
            with report.open() as stream:
                rows = {row["function"]: int(row["count"])
                        for row in csv.DictReader(stream)
                        if "peak_attach_plugin_" in row["function"]}
                assert rows == {f"{owner}!{symbol}": 10
                                for owner, symbol in targets}, rows
        except AssertionError:
            log.seek(0)
            print(log.read(), file=sys.stderr)
            raise
        finally:
            if target.poll() is None:
                os.killpg(target.pid, signal.SIGKILL)
                target.wait(timeout=5)
            target.stdout.close()
            target.stdin.close()
