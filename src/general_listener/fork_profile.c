#include "internal/general_listener/fork_profile.h"

#ifdef PEAK_HAVE_FORK_PROFILE

#include "internal/exec_raw_syscall.h"
#include "internal/general_listener/output_identity.h"
#include "logging.h"
#include "pthread_listener.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char* name;
    _Atomic uint64_t calls;
    _Atomic uint64_t timed_calls;
    _Atomic uint64_t timed_ns;
} PeakForkTarget;

enum {
    CHILD_IDLE,
    CHILD_ACTIVE,
    CHILD_FINISHED
};

enum {
    /* CSV heartbeat_status values. An enabled child may exit before tick 1. */
    HEARTBEAT_OFF,
    HEARTBEAT_RUNNING,
    HEARTBEAT_FAILED
};

static PeakForkTarget* targets;
static size_t target_count;
static bool timing_enabled;
static unsigned heartbeat_interval_us;
static double overhead_ratio;
static double call_cost_seconds;
static _Thread_local pid_t fork_caller_pid;
static pid_t fork_parent_pid;
static pid_t child_pid;
static uint64_t child_started_ns;
static _Atomic int child_state;
static _Atomic int heartbeat_status;
static _Atomic uint64_t heartbeat_ticks;
static _Atomic uint64_t time_sample_mask;

bool peak_fork_child_active;

_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2 &&
               ATOMIC_LLONG_LOCK_FREE == 2, "fork profiling requires lock-free counters");

#define RAW(number, a, b, c, d) \
    peak_exec_raw_syscall6((number), (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

static uint64_t
peak_fork_monotonic_ns(void)
{
    struct timespec now;
    if (RAW(SYS_clock_gettime, CLOCK_MONOTONIC, &now, 0, 0) != 0)
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void
peak_fork_prepare(void)
{
    fork_caller_pid = (pid_t)RAW(SYS_getpid, 0, 0, 0, 0);
}

static void
peak_fork_parent(void)
{
    if (targets != NULL && !pthread_listener_current_thread_excluded())
        peak_output_identity_note_fork_parent();
}

static void
peak_fork_child(void)
{
    int saved_errno = errno;

    fork_parent_pid = fork_caller_pid;
    child_pid = (pid_t)RAW(SYS_getpid, 0, 0, 0, 0);
    child_started_ns = peak_fork_monotonic_ns();
    if (peak_fork_child_active) {
        for (size_t i = 0; i < target_count; i++) {
            atomic_store_explicit(&targets[i].calls, 0, memory_order_relaxed);
            atomic_store_explicit(&targets[i].timed_calls, 0, memory_order_relaxed);
            atomic_store_explicit(&targets[i].timed_ns, 0, memory_order_relaxed);
        }
        atomic_store_explicit(&heartbeat_status, HEARTBEAT_OFF, memory_order_relaxed);
        atomic_store_explicit(&heartbeat_ticks, 0, memory_order_relaxed);
        atomic_store_explicit(&time_sample_mask, 0, memory_order_relaxed);
    }
    peak_fork_child_active = true;
    atomic_store_explicit(&child_state, CHILD_IDLE, memory_order_relaxed);
    errno = saved_errno;
}

void
peak_fork_profile_init(size_t count, char** names, unsigned interval_us,
                       double global_ratio, double cost_seconds)
{
    static bool initialized;
    if (initialized)
        return;
    initialized = true;

    PeakForkTarget* allocation = NULL;
    if (count == 0)
        goto register_handlers;
    if (names == NULL || peak_output_identity_fork_directory() == NULL ||
        count > SIZE_MAX / sizeof(PeakForkTarget))
        goto register_handlers;
    size_t size = count * sizeof(PeakForkTarget);
    for (size_t i = 0; i < count; ++i) {
        size_t length = names[i] != NULL ? strlen(names[i]) + 1 : 1;
        if (length > SIZE_MAX - size)
            goto register_handlers;
        size += length;
    }
    allocation = calloc(1, size);
    if (allocation == NULL)
        goto register_handlers;
    char* storage = (char*)(allocation + count);
    for (size_t i = 0; i < count; ++i) {
        const char* name = names[i] != NULL ? names[i] : "";
        size_t length = strlen(name) + 1;
        allocation[i].name = storage;
        atomic_init(&allocation[i].calls, 0);
        atomic_init(&allocation[i].timed_calls, 0);
        atomic_init(&allocation[i].timed_ns, 0);
        memcpy(storage, name, length);
        storage += length;
    }
    const char* enable = getenv("PEAK_FORK_HEARTBEAT");
    timing_enabled = enable != NULL && strcmp(enable, "1") == 0;
    heartbeat_interval_us = timing_enabled ? interval_us : 0;
    overhead_ratio = global_ratio;
    call_cost_seconds = cost_seconds;
    target_count = count;
    targets = allocation;

register_handlers:
    if (pthread_atfork(peak_fork_prepare, peak_fork_parent, peak_fork_child) != 0) {
        targets = NULL;
        target_count = 0;
        free(allocation);
        peak_log_warn("[peak] Could not register fork profiling handlers\n");
    } else if (count != 0 && allocation == NULL) {
        peak_log_warn("[peak] Fork child reports unavailable: could not prepare report path or allocate counters\n");
    }
}

static uint64_t
peak_fork_total_calls(void)
{
    uint64_t calls = 0;
    for (size_t i = 0; i < target_count; i++)
        calls += atomic_load_explicit(&targets[i].calls, memory_order_relaxed);
    return calls;
}

static void*
peak_fork_heartbeat(void* unused)
{
    (void)unused;
    pthread_listener_exclude_current_thread();
    const struct timespec interval = {
        .tv_sec = heartbeat_interval_us / 1000000,
        .tv_nsec = (heartbeat_interval_us % 1000000) * 1000L
    };
    uint64_t previous_ns = peak_fork_monotonic_ns();
    uint64_t previous_calls = peak_fork_total_calls();

    while (atomic_load_explicit(&child_state, memory_order_acquire) == CHILD_ACTIVE) {
        (void)RAW(SYS_nanosleep, &interval, 0, 0, 0);
        if (atomic_load_explicit(&child_state, memory_order_acquire) != CHILD_ACTIVE)
            break;
        uint64_t now_ns = peak_fork_monotonic_ns();
        uint64_t calls = peak_fork_total_calls();
        if (now_ns > previous_ns && overhead_ratio > 0.0 && call_cost_seconds > 0.0) {
            double elapsed_s = (double)(now_ns - previous_ns) * 1e-9;
            double factor = (double)(calls - previous_calls) * call_cost_seconds /
                            (elapsed_s * overhead_ratio);
            /* Each target starts with a timing sample. Subsequent calls
             * share a process-wide timing budget and need only a bit test. */
            uint64_t stride = 1;
            while ((double)stride < factor && stride < (UINT64_C(1) << 31))
                stride *= 2;
            atomic_store_explicit(&time_sample_mask, stride - 1, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&heartbeat_ticks, 1, memory_order_relaxed);
        previous_ns = now_ns;
        previous_calls = calls;
    }
    return NULL;
}

static void
peak_fork_start_heartbeat(void)
{
    pthread_t thread;
    pthread_attr_t attr;
    int status = pthread_attr_init(&attr);

    if (status == 0) {
        status = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (status == 0) {
            status = pthread_listener_create_fork_heartbeat(
                &thread, &attr, peak_fork_heartbeat, NULL);
        }
        pthread_attr_destroy(&attr);
    }
    atomic_store_explicit(&heartbeat_status,
                          status == 0 ? HEARTBEAT_RUNNING : HEARTBEAT_FAILED,
                          memory_order_relaxed);
}

static bool
peak_fork_activate(void)
{
    int state = atomic_load_explicit(&child_state, memory_order_relaxed);
    if (state == CHILD_IDLE &&
        atomic_compare_exchange_strong_explicit(&child_state, &state, CHILD_ACTIVE,
                                                memory_order_relaxed, memory_order_relaxed)) {
        state = CHILD_ACTIVE;
        if (heartbeat_interval_us != 0) {
            int saved_errno = errno;
            peak_fork_start_heartbeat();
            errno = saved_errno;
        }
    }
    return state == CHILD_ACTIVE;
}

bool
peak_fork_profile_try_count(size_t hook)
{
    if (hook >= target_count)
        return true;
    uint64_t mask = timing_enabled ?
        atomic_load_explicit(&time_sample_mask, memory_order_relaxed) : 0;
    if (timing_enabled && mask == 0)
        return false;
    if (!peak_fork_activate())
        return true;

    _Atomic uint64_t* calls = &targets[hook].calls;
    if (!timing_enabled) {
        atomic_fetch_add_explicit(calls, 1, memory_order_relaxed);
        return true;
    }

    uint64_t count = atomic_load_explicit(calls, memory_order_relaxed);
    while ((count & mask) != 0) {
        if (atomic_compare_exchange_weak_explicit(calls, &count, count + 1,
                                                  memory_order_relaxed, memory_order_relaxed))
            return true;
    }
    return false;
}

bool
peak_fork_profile_enter(size_t hook)
{
    if (hook >= target_count || !peak_fork_activate())
        return false;
    uint64_t index = atomic_fetch_add_explicit(&targets[hook].calls, 1, memory_order_relaxed);
    return timing_enabled && (index & atomic_load_explicit(&time_sample_mask, memory_order_relaxed)) == 0;
}

void
peak_fork_profile_leave(size_t hook, uint64_t start_ns, uint64_t end_ns)
{
    if (hook >= target_count || start_ns == 0 || start_ns < child_started_ns ||
        end_ns < start_ns ||
        atomic_load_explicit(&child_state, memory_order_relaxed) != CHILD_ACTIVE)
        return;
    atomic_fetch_add_explicit(&targets[hook].timed_ns, end_ns - start_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&targets[hook].timed_calls, 1, memory_order_release);
}

typedef struct {
    int fd;
    bool failed;
    size_t used;
    char bytes[4096];
} PeakForkOutput;

static void
peak_fork_flush(PeakForkOutput* out)
{
    size_t offset = 0;
    while (!out->failed && offset < out->used) {
        long n = RAW(SYS_write, out->fd, out->bytes + offset, out->used - offset, 0);
        if (n > 0)
            offset += (size_t)n;
        else if (n == 0 || errno != EINTR)
            out->failed = true;
    }
    out->used = 0;
}

static void
peak_fork_put(PeakForkOutput* out, char c)
{
    if (out->used == sizeof(out->bytes))
        peak_fork_flush(out);
    out->bytes[out->used++] = c;
}

static void
peak_fork_text(PeakForkOutput* out, const char* text)
{
    for (const char* p = text; *p != '\0'; ++p)
        peak_fork_put(out, *p);
}

static void
peak_fork_number(PeakForkOutput* out, uint64_t value)
{
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = '0' + value % 10;
        value /= 10;
    } while (value != 0);
    while (count != 0)
        peak_fork_put(out, digits[--count]);
}

static bool
peak_fork_write_report(const char* directory)
{
    if (RAW(SYS_mkdirat, AT_FDCWD, directory, 0700, 0) != 0 && errno != EEXIST)
        return false;
    int dir_fd = (int)RAW(SYS_openat, AT_FDCWD, directory,
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (dir_fd < 0)
        return false;

    PeakForkOutput out = { .fd = -1 };
    peak_fork_text(&out, "fork-");
    peak_fork_number(&out, (uint64_t)fork_parent_pid);
    peak_fork_put(&out, '-');
    peak_fork_number(&out, (uint64_t)child_pid);
    peak_fork_put(&out, '-');
    peak_fork_number(&out, child_started_ns);
    peak_fork_text(&out, ".csv");
    size_t name_size = out.used;
    peak_fork_text(&out, ".tmp");
    peak_fork_put(&out, '\0');
    char temporary[96], name[96];
    for (size_t i = 0; i < out.used; ++i)
        temporary[i] = out.bytes[i];
    for (size_t i = 0; i < name_size; ++i)
        name[i] = temporary[i];
    name[name_size] = '\0';
    out.used = 0;

    out.fd = (int)RAW(SYS_openat, dir_fd, temporary,
                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out.fd < 0) {
        (void)RAW(SYS_close, dir_fd, 0, 0, 0);
        return false;
    }
    peak_fork_text(&out, "function,count,timed_calls,timed_total_ns,fork_parent_pid,pid,heartbeat_ticks,heartbeat_status\n");
    uint64_t ticks = atomic_load_explicit(&heartbeat_ticks, memory_order_relaxed);
    int status = atomic_load_explicit(&heartbeat_status, memory_order_relaxed);
    for (size_t i = 0; i < target_count; ++i) {
        /* Acquire timing completions before reading their sums and entry
         * count, so a sampled return cannot exceed the reported calls. */
        uint64_t timed = atomic_load_explicit(&targets[i].timed_calls, memory_order_acquire);
        uint64_t ns = atomic_load_explicit(&targets[i].timed_ns, memory_order_relaxed);
        uint64_t calls = atomic_load_explicit(&targets[i].calls, memory_order_relaxed);
        if (calls == 0)
            continue;
        peak_fork_put(&out, '"');
        for (const char* p = targets[i].name; *p != '\0'; ++p) {
            if (*p == '"')
                peak_fork_put(&out, '"');
            peak_fork_put(&out, *p);
        }
        peak_fork_put(&out, '"');
        const uint64_t fields[] = {
            calls,
            timed,
            ns,
            (uint64_t)fork_parent_pid,
            (uint64_t)child_pid,
            ticks,
            (uint64_t)status
        };
        for (size_t j = 0; j < sizeof(fields) / sizeof(fields[0]); j++) {
            peak_fork_put(&out, ',');
            peak_fork_number(&out, fields[j]);
        }
        peak_fork_put(&out, '\n');
    }
    peak_fork_flush(&out);
    bool published = RAW(SYS_close, out.fd, 0, 0, 0) == 0 && !out.failed &&
                     RAW(SYS_renameat2, dir_fd, temporary, dir_fd, name) == 0;
    if (!published)
        (void)RAW(SYS_unlinkat, dir_fd, temporary, 0, 0);
    (void)RAW(SYS_close, dir_fd, 0, 0, 0);
    return published;
}

/* Normal termination runs user atexit callbacks before unload. The child
 * only reads its own counters here, never the parent's teardown objects. */
__attribute__((destructor)) void
peak_fork_profile_finish(void)
{
    if (!peak_fork_child_active)
        return;
    if ((pid_t)RAW(SYS_getpid, 0, 0, 0, 0) != child_pid)
        return;
    int expected = CHILD_ACTIVE;
    if (!atomic_compare_exchange_strong_explicit(&child_state, &expected, CHILD_FINISHED,
                                                 memory_order_acq_rel, memory_order_acquire))
        return;
    int saved_errno = errno;
    const char* directory = peak_output_identity_fork_directory();
    if (directory == NULL || !peak_fork_write_report(directory)) {
        static const char failure[] = "[peak] Could not publish fork child report\n";
        (void)RAW(SYS_write, STDERR_FILENO, failure, sizeof(failure) - 1, 0);
    }
    errno = saved_errno;
}

#endif
