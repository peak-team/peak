# PEAK-Patched Frida Gum Build Path

Linux x86_64 and Linux Arm64 builds require a current PEAK-patched Frida Gum
devkit with checked entry-range revision 5, a linkable revision query, and the
native entry-range classifier. The default patched provider also exposes the PC
classification and safe-point hooks described in
`docs/physical-detach-controller.md`. On these Linux architectures the
default `auto` provider downloads the Frida Gum devkit, copies it to a
PEAK-patched devkit directory, guards Gum's online in-memory ELF fallback, and
appends PEAK's Gum PC API implementation to the archive. On x86_64 it also
routes attach-time redirect resolution through PEAK's exact-entry API. On macOS
x86_64 and Arm64, the default provider downloads a pinned stock devkit. Other
platforms/architectures require a caller-provided Frida Gum provider.

## Default Provider

With no extra options, PEAK downloads the pinned Frida Gum devkit and applies
the PEAK patch on Linux x86_64 and Arm64. On macOS x86_64 and Arm64 it downloads
a pinned stock devkit; other platforms/architectures require a caller-provided
Frida Gum provider:

```sh
cmake -S . -B build
```

For controlled HPC or offline installs, explicitly set `PEAK_FETCH_DEPS=OFF`
and provide `FRIDA_GUM_LIBRARIES` and `FRIDA_GUM_INCLUDE_DIRS` from the site
devkit, or select `PEAK_FRIDA_GUM_PROVIDER=patched-devkit` with a
caller-provided patched-devkit root.

macOS Arm64 v1 is an exception: it requires PEAK's default downloaded,
hash-pinned Frida Gum 17.15.3 devkit. Its startup target-identity check directly
uses the exported Arm64 redirect reader, and its physical-detach bridge mirrors
the pinned private context layout. Caller-provided Gum compatibility for this
path is deferred to issue #80 instead of being assumed from headers alone.

On Linux x86_64 and Linux Arm64 this produces
`frida-gum-peak-patched/libfrida-gum.a` in the build tree and validates that the
linked headers and archive expose the architecture-specific PEAK ABI.
The four downloadable Frida Gum 17.15.3 archives are pinned with SHA-256 hashes in
`cmake/frida-gum-download.cmake`.

The Linux patched devkit also edits Frida's `gumelfmodule.c.o` archive member.
Frida Gum 17.x can continue symbol scanning by treating a module base address as
an online in-memory ELF source when the module path cannot be opened. PEAK keeps
that newer fallback path, but guards the inlined ELF-header load before Gum
parses a memory-fallback source. Normal online modules whose path was opened
successfully keep Gum's original live-memory parsing path. When Gum is using the
module base address itself as `file_data`, the patch first performs a bounded
self-read of the first 64 bytes, then verifies ELF magic, class, native
little-endian data encoding, identity version, `e_version`, ELF header size,
program/section header entry sizes for non-empty tables, table offset lower
bounds, and offset-plus-table-size overflow. Invalid memory sources return Gum's
normal invalid-header error so the caller can skip that module instead of
crashing while interpreting arbitrary loader memory as ELF metadata.

Every Linux x86_64 and Arm64 provider is checked at configure time, including
caller-managed `FRIDA_GUM_LIBRARIES` / `FRIDA_GUM_INCLUDE_DIRS`, `prebuilt`, and
`patched-devkit`. The linked archive and header must provide checked entry-range
revision 5 through a linkable revision query and native entry-range classifier.
Stock devkits and earlier checked entry-range revisions are rejected.
`auto-patched-devkit` patches the stock devkit downloaded by CMake.
`PEAK_REQUIRE_GUM_PEAK_API=OFF` does not bypass the entry-range check.

Revision 3 retains the pinned Arm64 suffix backedge walker and supplements
direct branch targets in the first 16 entry bytes within the same fixed
1024-byte budget. Each classifier call reuses its current safe-read window to
avoid overlapping copies across branch targets. Failure conservatively limits
the range to 4 bytes. This is not a whole-function or indirect-control-flow
proof.

Revision 5 includes revision 4’s overlapping Arm64 literal-read checks and
x86 EIP-relative and segmented memory checks. Revision 5 also rejects x86
IP-relative bit accesses with register indices because the effective address
depends on the runtime index.

Auto-patching replaces the pinned native relocator source. The original source
is pinned by SHA-256 in `cmake/frida-gum.cmake`; a controlled offline auto-patch
build must cache that exact source through `PEAK_GUM_RELOCATOR_SOURCE_DIR` as well
as the devkit. Offline builds that supply an already patched devkit must update
its archive and header together to revision 5. No source download is needed for
that caller-provided patched devkit.

## Patched Devkit Provider

Build or unpack a PEAK-patched Frida Gum devkit outside the PEAK source tree,
then point CMake at it:

```sh
cmake -S . -B build-patched-gum \
  -DPEAK_FRIDA_GUM_PROVIDER=patched-devkit \
  -DPEAK_PATCHED_GUM_ROOT=/path/to/patched/frida-gum-devkit
```

The devkit root may contain `frida-gum.h` and `libfrida-gum.a` directly, or use
the common `include/` plus `lib/` or `lib64/` layout. If the layout is unusual,
set these directly:

```sh
cmake -S . -B build-patched-gum \
  -DPEAK_FRIDA_GUM_PROVIDER=patched-devkit \
  -DPEAK_PATCHED_GUM_INCLUDE_DIR=/path/to/include \
  -DPEAK_PATCHED_GUM_LIBRARY=/path/to/libfrida-gum.a
```

Selecting `patched-devkit` fails configuration unless the selected headers and
`libfrida-gum.a` expose the current revision query, native entry-range classifier, and a linkable
PEAK PC-classification API. Linux x86-64 and Arm64 also require unwind
frame revision 9 and deferred module-sync revision 6 for fork-safe thread
cleanup and module mutation. Unwind frame revision 7 clears Gum context
when glibc reuses a vanished thread's stack in a fork child. Revision 8
protects embedded GLib slice initialization and slab locks across fork.
Revision 9 lets the allocation hook skip profiler-internal unwind work.
Rebuild the header and archive together when
upgrading from an older revision.
On Linux x86_64,
the devkit must also expose the exact-entry attach API shown below; otherwise
Gum can follow an exported tail jump and attribute wrapper calls to the
downstream implementation. See
[Runtime `dlopen` profiling](dlopen-profiling.md#exact-exported-entry-attribution)
for the profiling-level contract.

```c
#define GUM_PEAK_PC_API_VERSION 1

typedef struct _GumPeakFunctionContext GumPeakFunctionContext;

typedef enum {
    GUM_PEAK_PC_SAFE = 0,
    GUM_PEAK_PC_AT_PATCH_ENTRY,
    GUM_PEAK_PC_IN_ENTER_TRAMPOLINE,
    GUM_PEAK_PC_IN_INVOKE_TRAMPOLINE,
    GUM_PEAK_PC_IN_LEAVE_TRAMPOLINE,
    GUM_PEAK_PC_IN_DISPATCH,
    GUM_PEAK_PC_UNKNOWN
} GumPeakPcState;

gboolean gum_interceptor_peak_classify_pc(
    GumInterceptor * interceptor,
    gpointer function_address,
    GumInvocationListener * listener,
    gpointer pc,
    GumPeakFunctionContext ** ctx,
    GumPeakPcState * state);

gpointer gum_interceptor_peak_safe_pc(
    GumPeakFunctionContext * ctx,
    gpointer pc,
    GumPeakPcState state);

typedef struct _GumPeakPcDiagnostics GumPeakPcDiagnostics;

gboolean gum_interceptor_peak_get_pc_diagnostics(
    GumInterceptor * interceptor,
    gpointer function_address,
    GumInvocationListener * listener,
    GumPeakPcDiagnostics * diagnostics);

gboolean gum_interceptor_peak_get_function_patch(
    GumInterceptor * interceptor,
    gpointer function_address,
    GumInvocationListener * listener,
    guint8 * active_patch,
    guint8 * original_prologue,
    guint * prologue_len);

guint gum_interceptor_peak_abi_fingerprint(void);

#if defined(__x86_64__) || defined(__amd64__)
#define GUM_PEAK_EXACT_ATTACH_API_VERSION 1

GumAttachReturn gum_interceptor_peak_attach_exact(
    GumInterceptor * interceptor,
    gpointer function_address,
    GumInvocationListener * listener,
    const GumAttachOptions * options);
#endif
```

For custom Gum paths that are not selected through `patched-devkit`, set both
`FRIDA_GUM_LIBRARIES` and `FRIDA_GUM_INCLUDE_DIRS`. Linux x86_64 and Arm64 still
require revision 5 entry-range validation. `PEAK_REQUIRE_GUM_PEAK_API=ON` also
requests the full PEAK PC API validation for a custom provider. The entry-range
check alone does not establish PC classification or unwind API availability.

## Fork safety in Linux preload builds

A computing child may need a new Gum thread context on its first timed
call. The preload library configures the embedded GLib to allocate slices
from Gum's heap. GLib still takes its slice initialization mutex on first
use by each thread and its slab mutex during deferred thread cleanup.

Before fork, PEAK locks the x86 unwind owner list where present, the Gum
thread-context table, the GLib slice initialization and slab mutexes, and
the two Gum allocator arenas, in that order. Parent and child release the
locks in reverse order. The fork handlers perform this coordination
outside ordinary target entry.

The patcher checks architecture-specific SHA-256 fingerprints of the
original `gummemory.c.o` and `gslice.c.o` members from the pinned 17.15.3
Linux x86-64 and Arm64 devkits. Unrecognized layouts are rejected before
the patcher exposes their allocator state. Recheck the layouts when
upgrading Gum and rebuild externally provided patched devkits to pick up
the fork changes.

In a Linux glibc preload, PEAK forwards the application's first
`__register_atfork` call after registering its own callbacks. Registration
preserves the application's callback pointers and DSO handle. The callbacks
remain dormant until Gum initializes. Prepare handlers run in reverse
order, so an application handler can create and join a profiled worker
before Gum takes its locks. The parent and child release those locks
before application callbacks run. Child measurements start in a fresh
mapping, even when an early application child callback exits immediately.

This ordering covers registrations that resolve through the preload
library. Private libc calls, direct symbol lookups and handlers already
registered when the library is dynamically loaded can bypass this ordering.
The same-thread reentry guard still protects those cases. An unobserved
handler waiting for another thread that needs a held Gum lock can block.

## Runtime Behavior

PEAK wires the selected Gum provider into runtime capability checks. Strict
mode is the default, so PEAK refuses guarded target Gum mutation if the selected
Gum headers do not expose the PEAK API. The only unguarded target mutation is
the initial pre-controller attach when `/proc/self/task` confirms exactly one
task; detach, reattach, runtime attach, and shutdown never use that exception.
On Linux x86_64, requesting PEAK API validation also requires the exact-entry
API and fails at configure time if it is absent. `PEAK_DETACH_BACKEND=helper`
forces the external ptrace helper,
`PEAK_DETACH_BACKEND=signal` forces the in-process strict signal backend, and
plain unset/`strict`/`auto` selects the in-process signal backend by default
for Linux x86_64 and Arm64 preload. This avoids adding a persistent child to
applications that wait for all children when signal setup succeeds. If default
signal setup fails, PEAK refuses guarded physical mutation without
creating an implicit helper child.
A custom `PEAK_DETACH_HELPER` path
opts into helper-first auto selection outside MPI when `ptrace_scope` permits.
Live attach requires the external helper.
Auto also falls back to signal when helper startup is unavailable or a
structured helper STOP response reports permission denied, timeout, or
unsupported. Helper protocol loss or no-response after STOP remains fail-stop
because the controller cannot prove whether target threads were already stopped.

A Linux x86_64 or Arm64 stock devkit is rejected during configuration. With a
current patched devkit, PEAK uses a strict stop backend to hold every non-controller
Linux TID, read PCs, let the in-process controller classify those PCs through
the patched Gum API, optionally move audited trampoline PCs to Gum-provided safe
PCs, perform the physical patch write while all other threads remain stopped or
parked, and then detach/resume or release the threads. Gum bookkeeping detach is
intentionally deferred until after the strict backend releases threads, or until
final shutdown, so PEAK restores the target entry without asking
non-thread-safe Gum code to modify live patches in the dangerous window.

The signal backend is intended for ptrace-restricted environments. It reserves
an available real-time signal for PEAK, installs a protective lease handler,
guards that lease through the common dynamically linked libc signal APIs, and
sends thread-directed stop requests with hidden `rt_tgsigqueueinfo` cookies so
unrelated user signal traffic cannot satisfy a PEAK parked-thread slot. User
attempts through those libc APIs to steal, block, wait on, signalfd-use,
timer/mqueue/AIO-generate, or send the reserved signal cause PEAK to migrate its
lease to another available unblocked RT signal before forwarding the user call.
PEAK also guards dynamically linked `syscall()` calls for the common signal
syscalls that can steal, block, wait on, consume, or generate the reserved RT
signal. If PEAK cannot migrate because the signal was forced, no replacement is
available, or a mutation window is active, the user call fails with `EINVAL` and
signal-backed mutation remains fail-closed. Direct syscall instructions from
inline assembly, static code outside the preload symbol path, or JIT code are
outside this wrapper boundary, but an actual delivered reserved signal without a
valid PEAK cookie contaminates the signal backend and makes signal-backed
mutation fail closed. The backend parks threads in an
async-signal-safe atomic corridor, confirms each required PC rewrite before
release, revalidates `/proc/self/task` immediately before byte writes, and
holds PEAK's pthread-start gate until `finish_hook_mutation` releases the
mutation window. Existing-hook mutations require Gum PC diagnostics; missing
corridor metadata is a fail-closed classification error. Signal-backed physical
mutation also requires the `pthread_create` wrapper to confirm that the thread
creation gate is installed. A stolen handler, unexpected non-cookie delivery,
truly blocked reserved signal, missing arrival, unknown PC, failed rewrite,
missing pthread gate, or failed release is fail-closed; after a physical
byte/register mutation starts, failed release is fatal.

The helper is currently built on Linux x86_64 and Linux Arm64 and installed at
the configured `${CMAKE_INSTALL_BINDIR}/peak_detach_helper` path (by default,
`bin/peak_detach_helper`). At runtime, `PEAK_DETACH_HELPER` has priority when
set. Otherwise the library first tries the conventional relative
`../bin/peak_detach_helper` probe derived from the loaded `libpeak.so` location,
then a same-directory helper for local packaging, the configured install-prefix
path, and finally the configured build-tree helper path. The relative probe is a
convenience fallback, not a promise that an installation remains relocatable.
The build-tree fallback is last so installed libraries do not prefer stale
helpers left behind by an old build directory.

The controller launches the helper with a duplicated sanitized environment,
strips `LD_PRELOAD`, `LD_AUDIT`, and `PEAK_*`, moves the protocol socket to a
fixed descriptor, closes inherited descriptors when the kernel supports
`close_range`, and resets inherited helper state after `fork()`. The mutation
guard is a recursive pthread mutex so PEAK's own helper `fork()` cannot deadlock
against the atfork prepare handler while strict prepare already owns the guard.
The helper binds to the first target PID it serves, so a forked child cannot
reuse the parent's helper socket for a different process.

Hook-level shutdown mutations release stopped threads with `RESUME`; PEAK sends
one final helper `SHUTDOWN` after all hook teardown work is complete rather than
leaving helper teardown to descriptor close. If PEAK loses contact with the
helper after a STOP window, or if the helper reports `RELEASE_FAILED` because it
could not prove STOP cleanup released all tracees, strict mode terminates the
process instead of running with an unknown stopped-thread state. Helper writes
use `MSG_NOSIGNAL` and the helper ignores `SIGPIPE`, so controller disconnects
cannot skip cleanup by terminating the helper in the middle of a response. The
controller's fatal diagnostic write is nonblocking so a full stderr pipe cannot
hold stopped tracees indefinitely.

On Linux systems where `PR_SET_PTRACER` is unavailable (`EINVAL`/`ENOSYS`), PEAK
continues and lets the helper's actual `ptrace` operation decide whether the
stop is permitted. `EPERM`/`EACCES` from `PR_SET_PTRACER` or `ptrace` still fail
closed.
