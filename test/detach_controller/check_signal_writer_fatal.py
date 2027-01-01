import fcntl
import os
import subprocess
import sys

exe = sys.argv[1]
mode = sys.argv[2]
if mode == "partial":
    p = subprocess.run([exe, "signal-memory-partial"], capture_output=True, timeout=10)
    if p.returncode == 77:
        sys.exit(77)
    if p.returncode != 128 or b"short signal patch" not in p.stderr:
        raise RuntimeError((p.returncode, p.stdout, p.stderr))
else:
    for full in (False, True):
        read_fd, write_fd = os.pipe()
        try:
            flags = fcntl.fcntl(write_fd, fcntl.F_GETFL)
            filled = 0
            if full:
                fcntl.fcntl(write_fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)
                while True:
                    try:
                        filled += os.write(write_fd, b"x" * 4096)
                    except BlockingIOError:
                        break
                fcntl.fcntl(write_fd, fcntl.F_SETFL, flags)
            p = subprocess.run([exe, "fatal-no-io"], stderr=write_fd, timeout=10)
            if p.returncode != 128 or fcntl.fcntl(write_fd, fcntl.F_GETFL) != flags:
                raise RuntimeError((full, p.returncode, flags))
            # A fatal path must not produce a diagnostic even when stderr is
            # writable. Check content without assuming a particular pipe size.
            os.set_blocking(read_fd, False)
            observed = bytearray()
            while True:
                try:
                    chunk = os.read(read_fd, 4096)
                except BlockingIOError:
                    break
                if not chunk:
                    break
                observed.extend(chunk)
            if observed != b"x" * filled:
                raise RuntimeError("fatal release wrote to inherited stderr")
        finally:
            os.close(write_fd)
            os.close(read_fd)
