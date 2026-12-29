# Exec-Chain Profiling

PEAK can continue profiling when an instrumented process starts another
program. This is useful for launchers, workflow drivers, and applications that
replace themselves with a later program image.

## Controls

| Variable | Default | Purpose |
| --- | --- | --- |
| `PEAK_EXEC_CHAIN` | disabled | Explicit startup opt-in to keep PEAK available to an eligible child by carrying or adding PEAK's library to the child's `LD_PRELOAD`. |
| `PEAK_EXEC_CHECKPOINT` | disabled | Explicit startup opt-in to write a best-effort profiling checkpoint before a direct exec. The checkpoint performs allocation and I/O. This does not enable exec-chain environment handling. |
| `PEAK_EXEC_PROPAGATE_PEAK_ENV` | enabled | Copy missing `PEAK_*` settings from the parent environment into a child environment. Set to `0` to require each child environment to provide its own PEAK settings. |

The constructor caches the two startup options after resolving the real libc
symbols. If both are absent or false, the array-based exec and spawn wrappers
directly call those primed functions before inspecting arguments or the
environment, tracing, checkpointing, allocation, TLS bookkeeping, or lazy
symbol resolution. The variadic `execl`, `execlp`, and `execle` adapters must
first scan a bounded argument list into a stack array, then call the
corresponding primed libc function directly without allocation or rich
handling. `execvp` and `execlp` use libc's independently resolved `execvp`, not
the optional GNU `execvpe`. A call-specific child environment cannot enable
either feature in this mode. Once the rich owner path is enabled, a child
environment may still disable either feature for that call;
`PEAK_EXEC_CHAIN` and `PEAK_EXEC_CHECKPOINT` remain independent.

Before constructor publication on Linux x86_64/aarch64, direct-path wrappers
use raw kernel exec calls. `execvp`, `execvpe`, and `execlp` instead perform a
bounded PATH scan with stack storage and issue each candidate through the same
raw kernel path. On unsupported raw-syscall architectures, pre-constructor
exec wrappers preserve native behavior through libc resolution; the
resolver-free async-signal-safe guarantee is therefore limited to Linux
x86_64/aarch64. `posix_spawn` and `posix_spawnp` retain libc symbol resolution
in that narrow window on every architecture to preserve native file-action,
attribute, and return-value semantics, so pre-constructor spawn calls are not
async-signal-safe.

The explicit child environment is authoritative. Its values, including a
`PEAK_*` value that differs from the parent, are preserved. With propagation
enabled, PEAK copies only parent `PEAK_*` entries that the child did not
provide. This matters for callers of APIs that accept an `envp` argument:
provide the desired child settings there rather than relying on the parent.

PEAK preserves existing `LD_PRELOAD` entries. It adds PEAK's library only when
profiling is already active, PEAK work is requested, or PEAK is already present
in the current or child environment. When PEAK newly adds its library and the
child has no `LD_LIBRARY_PATH`, it may carry the loader path needed to find
that library. In this case, PEAK copies the complete, nonempty parent
`LD_LIBRARY_PATH` value cached when PEAK's constructor ran; it does not derive
or narrow the path to libpeak-only directories. PEAK does not add that
loader-path entry merely because it is propagating `PEAK_*` settings or
preserving an existing PEAK preload.

## Supported APIs

The runtime handles the common exec families: `execve`, `execv`, `execvp`,
`execvpe`, `execl`, `execlp`, `execle`, and `fexecve`, plus Linux `execveat`.
Linux x86_64 and aarch64 builds also handle raw
`syscall(SYS_execve, ...)` and `syscall(SYS_execveat, ...)` calls. PEAK also
handles `posix_spawn` and `posix_spawnp`.

The checkpoint applies to direct exec-family calls, not `posix_spawn` calls.
`posix_spawn` can still receive the exec-chain child environment.

The optional checkpoint is not async-signal-safe and is best-effort: an
unavailable snapshot simply does not produce a checkpoint. With either startup
opt-in enabled, the rich direct-exec handling may inspect environments,
allocate, trace, and checkpoint, so it is not async-signal-safe for arbitrary
application signal handlers. With both startup options disabled, the direct
array-based wrappers take the primed bypass described above; variadic adapters
still perform their bounded stack scan.

Checkpoint CSV rows count completed calls only and omit calls that are still in flight.

## Forked Children and Internal Helpers

### CPU workers that continue after fork

Linux x86-64 and Arm64 preload counts calls to inherited, installed CPU
targets. Each fork creates a fresh private mapping for the child's PID,
start time, counters, heartbeat and sampling budget. Only launch settings,
selector names and the output location are needed from the parent.
The child never claims a parent accounting slot or merges its data into
the parent. Nested forks start from zero as well. A return
from a call entered before the fork does not count as a new child call.
An entry that was already physically detached in the parent has no
interceptor in the child. This does not recreate a parent's MPI, CUDA,
memory, JIT, loader or patch controller in the child.

By default a child counts calls without starting a thread. For workers
that continue computing in a normal threaded environment, request their
own timing heartbeat before launching the application.

```sh
PEAK_FORK_HEARTBEAT=1 PEAK_HEARTBEAT_INTERVAL=0.1 \
PEAK_TARGET_FILE=targets.txt LD_PRELOAD=/path/to/libpeak.so ./application
```

Only select this mode when the child can use pthreads and the C runtime.
In particular a child restricted to async-signal-safe operations until
exec must keep it off. The child starts its private heartbeat on
the first profiled call after PEAK's child setup. Calls in earlier glibc
child handlers can already contribute measurements without starting
the heartbeat. Each heartbeat uses the
previous interval's call count, calibrated callback time and global
target ratio to choose a power-of-two timing stride. The first call of
each function in a counter row is timed. Every observed entry is counted
even when its duration is not measured. Setting the interval to zero with child timing
enabled times every call without a worker. The child does not patch code
using inherited controller locks. Entry and counting costs remain even at
the largest stride, so the ratio cannot guarantee a wall-clock bound.

To reduce contention, the first threads to enter a child target claim
separate rows of counters. Up to 64 private rows share a 1 MiB limit,
and later threads use one shared row. Thread exit does not discard counts.
The heartbeat and report sum all claimed rows, including the shared one.

A root report identifies the family directory in the text output and in
the CSV metadata row `PEAK_FORK_REPORT_DIRECTORY=<absolute path>`. Each
reporting descendant writes `fork-<parent pid>-<pid>-<start ns>.csv`
under that directory, even for fixed parent filename templates. When it
writes its own report, the root lists published reports with their PID
and parent PID in the text output and one `PEAK_FORK_CHILD_REPORT=<path>`
metadata row per file in the CSV. It does not wait for a child to exit.
Use the directory to find reports published after the root exits. Only
children with observed calls produce files. The location is reserved
on fork and may be empty or absent while descendants run, after a failed
fork or when all children immediately exec. Return from `main`, `exit`,
`_exit` and `_Exit` publish the child's observed counts at process exit.
Direct kernel termination, fatal signals and exec without such an exit do
not publish a final child file. Quiesce worker threads before exit for a
complete snapshot. The directory is shared by descendants, and the two
PID fields identify immediate parentage.

| Child CSV field | Meaning |
| --- | --- |
| `function`, `count` | Startup selector and observed entries in this process |
| `timed_calls`, `timed_total_ns` | Completed timed calls and summed inclusive nanoseconds for those samples only |
| `fork_parent_pid`, `pid` | PID of the forking process and PID of the reporting child |
| `heartbeat_ticks` | Completed sampling intervals |
| `heartbeat_status` | 0 disabled, 1 started, 2 thread creation failed. A short worker can finish before the first tick |

### Exec and helper boundaries

After `fork()` or `vfork()`, PEAK uses a bounded, allocation-free child path
before the subsequent exec. It does not run the normal checkpoint or mutate
shared runtime state there. If it cannot safely inspect or construct the child
environment, it falls back to the original environment and lets the requested
exec proceed. Secure-execution mode also suppresses preload injection.

PEAK's own detach helper is an internal control process, not an exec-chain
target. It starts with loader and `PEAK_*` settings removed and with
`PEAK_EXEC_CHAIN=0`, so it does not inherit application profiling or start a
further chain.

## Practical Limits

- Exec-chain support is for dynamically loaded Linux processes. A static
  executable cannot load PEAK through `LD_PRELOAD`.
- Secure-execution rules can cause the dynamic loader to ignore preload
  variables; PEAK deliberately does not attempt to bypass them.
- A child that intentionally supplies a minimal environment must include the
  PEAK configuration it needs, or leave propagation enabled for missing
  `PEAK_*` settings.
- The bounded fork-child path may decline to modify unusually large, malformed,
  or unreadable environments. The child still follows the original exec
  request, but PEAK may not continue into that program.
- Exec-family calls from arbitrary application signal handlers require both
  startup options to remain disabled. Array-based wrappers then delegate
  directly to libc; variadic adapters still inspect the bounded argument list
  on the caller's stack before delegating. The underlying libc API's own
  async-signal-safety contract still applies.
- The platform-selection configuration contract evaluates synthetic CMake
  target metadata against the production predicate. It verifies that
  unsupported shapes leave raw syscalls and the detach helper disabled, do not
  enable ASM, and omit the syscall trampoline while a portable probe object is
  compiled with the configured host compiler.
