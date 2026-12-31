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
            if full:
                fcntl.fcntl(write_fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)
                while True:
                    try:
                        os.write(write_fd, b"x" * 4096)
                    except BlockingIOError:
                        break
                fcntl.fcntl(write_fd, fcntl.F_SETFL, flags)
            p = subprocess.run([exe, "fatal-no-io"], stderr=write_fd, timeout=10)
            if p.returncode != 128 or fcntl.fcntl(write_fd, fcntl.F_GETFL) != flags:
                raise RuntimeError((full, p.returncode, flags))
        finally:
            os.close(write_fd)
            os.close(read_fd)
