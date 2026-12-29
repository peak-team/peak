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
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    _Atomic uint64_t calls;
    _Atomic uint64_t timed_calls;
    _Atomic uint64_t timed_ns;
} PeakForkCounter;

enum {
    FORK_ROW_CACHE_GAP = 128,
    FORK_ROW_MAX_PRIVATE = 64,
    FORK_ROW_MAX_BYTES = 1024 * 1024
};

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

typedef struct {
    pid_t parent_pid;
    pid_t pid;
    uint64_t started_ns;
    _Atomic int state;
    _Atomic bool early;
    _Atomic int heartbeat_status;
    _Atomic uint64_t heartbeat_ticks;
    _Atomic uint64_t time_sample_mask;
    _Atomic size_t rows_claimed;
    PeakForkCounter counters[];
} PeakForkChild;

static const char** targets;
static size_t target_count;
static size_t counter_stride;
static size_t private_rows;
static size_t child_size;
static bool timing_enabled;
static unsigned heartbeat_interval_us;
static double overhead_ratio;
static double call_cost_seconds;
/* Each address space has one PID, including after nested forks. Keep
 * just a one-based row index in TLS to fit the preload DSO's TLS budget. */
static _Atomic pid_t process_pid;
static _Thread_local _Atomic unsigned local_row
    __attribute__((tls_model("initial-exec")));
static PeakForkChild* child;

bool peak_fork_child_active;

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2 &&
               ATOMIC_LONG_LOCK_FREE == 2 &&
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
peak_fork_parent(void)
{
    if (targets != NULL && !pthread_listener_current_thread_excluded())
        peak_output_identity_note_fork_parent();
}

static PeakForkCounter*
peak_fork_counter_row(size_t row)
{
    return child->counters + row * counter_stride;
}

static size_t
peak_fork_used_rows(void)
{
    return atomic_load_explicit(&child->rows_claimed, memory_order_relaxed);
}

static PeakForkCounter*
peak_fork_counter(size_t hook)
{
    unsigned local = atomic_load_explicit(&local_row, memory_order_relaxed);
    if (__builtin_expect(local == 0, 0)) {
        size_t row = peak_fork_used_rows();
        while (row < private_rows &&
               !atomic_compare_exchange_weak_explicit(
                   &child->rows_claimed, &row, row + 1,
                   memory_order_relaxed, memory_order_relaxed))
            ;
        /* Row zero is shared by threads beyond the private-row limit. */
        unsigned candidate = row < private_rows ? (unsigned)row + 2 : 1;
        /* A signal handler can publish this thread's row while it is
         * claiming one. Keep the published row for both entries and returns. */
        if (atomic_compare_exchange_strong_explicit(&local_row, &local, candidate,
                                                    memory_order_relaxed, memory_order_relaxed))
            local = candidate;
    }
    return &peak_fork_counter_row(local - 1)[hook];
}

static void
peak_fork_reset_child(bool early)
{
    int saved_errno = errno;
    pid_t parent_pid = atomic_load_explicit(&process_pid, memory_order_acquire);
    if (parent_pid == 0)
        return;
    pid_t pid = (pid_t)RAW(SYS_getpid, 0, 0, 0, 0);
    atomic_store_explicit(&process_pid, pid, memory_order_relaxed);
    PeakForkChild* inherited = child;
    child = NULL;
    if (inherited != NULL)
        (void)RAW(SYS_munmap, inherited, child_size, 0, 0);
    atomic_store_explicit(&local_row, 0, memory_order_relaxed);
    if (child_size != 0) {
        long mapping = peak_exec_raw_syscall6(SYS_mmap, 0, (long)child_size,
                                              PROT_READ | PROT_WRITE,
                                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping != -1) {
            /* Linux supplies zero-filled storage. On these targets, zero is
             * the initial representation of all lock-free integer atomics. */
            PeakForkChild* fresh = (PeakForkChild*)mapping;
            fresh->parent_pid = parent_pid;
            fresh->pid = pid;
            fresh->started_ns = peak_fork_monotonic_ns();
            atomic_init(&fresh->early, early);
            child = fresh;
        } else {
            static const char failure[] = "[peak] Could not allocate fork child profile\n";
            (void)RAW(SYS_write, STDERR_FILENO, failure, sizeof(failure) - 1, 0);
        }
    }
    peak_fork_child_active = true;
    errno = saved_errno;
}

__attribute__((visibility("hidden"))) void
peak_fork_profile_early_child(void)
{
    peak_fork_reset_child(true);
}

static void
peak_fork_child(void)
{
    int saved_errno = errno;
    if (atomic_load_explicit(&process_pid, memory_order_acquire) !=
        (pid_t)RAW(SYS_getpid, 0, 0, 0, 0)) {
        peak_fork_reset_child(false);
    } else if (child != NULL) {
        /* Keep earlier application handlers' observations. The next
         * invocation can start the heartbeat. */
        atomic_store_explicit(&child->early, false, memory_order_relaxed);
    }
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

    if (count == 0 || names == NULL || peak_output_identity_fork_directory() == NULL)
        goto register_handlers;

    /* Leave a cache-line gap without requiring an aligned allocation. */
    const size_t padding = (FORK_ROW_CACHE_GAP + sizeof(PeakForkCounter) - 1) /
                           sizeof(PeakForkCounter);
    if (count > (SIZE_MAX - sizeof(PeakForkChild)) / sizeof(PeakForkCounter) - padding)
        goto register_handlers;
    size_t stride = count + padding;
    size_t row_bytes = stride * sizeof(PeakForkCounter);
    size_t rows = FORK_ROW_MAX_BYTES / row_bytes;
    if (rows > FORK_ROW_MAX_PRIVATE)
        rows = FORK_ROW_MAX_PRIVATE;
    size_t size = count * sizeof(*targets);
    for (size_t i = 0; i < count; ++i) {
        size_t length = names[i] != NULL ? strlen(names[i]) + 1 : 1;
        if (length > SIZE_MAX - size)
            goto register_handlers;
        size += length;
    }
    targets = malloc(size);
    if (targets == NULL)
        goto register_handlers;
    counter_stride = stride;
    private_rows = rows;
    target_count = count;
    child_size = sizeof(PeakForkChild) + (rows + 1) * row_bytes;
    char* storage = (char*)(targets + count);
    for (size_t i = 0; i < count; ++i) {
        const char* name = names[i] != NULL ? names[i] : "";
        size_t length = strlen(name) + 1;
        targets[i] = storage;
        memcpy(storage, name, length);
        storage += length;
    }
    const char* enable = getenv("PEAK_FORK_HEARTBEAT");
    timing_enabled = enable != NULL && strcmp(enable, "1") == 0;
    heartbeat_interval_us = timing_enabled ? interval_us : 0;
    overhead_ratio = global_ratio;
    call_cost_seconds = cost_seconds;

register_handlers:
    if (pthread_atfork(NULL, peak_fork_parent, peak_fork_child) != 0) {
        free(targets);
        targets = NULL;
        target_count = 0;
        child_size = 0;
        peak_log_warn("[peak] Could not register fork profiling handlers\n");
    } else {
        /* The early callback may run in a child while startup is still
         * publishing the report configuration or registering this callback. */
        atomic_store_explicit(&process_pid, (pid_t)RAW(SYS_getpid, 0, 0, 0, 0),
                              memory_order_release);
        if (count != 0 && targets == NULL)
            peak_log_warn("[peak] Fork child reports unavailable: could not prepare report path or copy selectors\n");
    }
}

static uint64_t
peak_fork_total_calls(void)
{
    uint64_t calls = 0;
    size_t used_rows = peak_fork_used_rows();
    for (size_t row = 0; row <= used_rows; ++row) {
        PeakForkCounter* entries = peak_fork_counter_row(row);
        for (size_t i = 0; i < target_count; ++i)
            calls += atomic_load_explicit(&entries[i].calls, memory_order_relaxed);
    }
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

    while (atomic_load_explicit(&child->state, memory_order_acquire) == CHILD_ACTIVE) {
        (void)RAW(SYS_nanosleep, &interval, 0, 0, 0);
        if (atomic_load_explicit(&child->state, memory_order_acquire) != CHILD_ACTIVE)
            break;
        uint64_t now_ns = peak_fork_monotonic_ns();
        uint64_t calls = peak_fork_total_calls();
        if (now_ns > previous_ns && overhead_ratio > 0.0 && call_cost_seconds > 0.0) {
            double elapsed_s = (double)(now_ns - previous_ns) * 1e-9;
            double factor = (double)(calls - previous_calls) * call_cost_seconds /
                            (elapsed_s * overhead_ratio);
            /* Each row starts with a timing sample per target. Subsequent
             * calls share a process-wide stride and need only a bit test. */
            uint64_t stride = 1;
            while ((double)stride < factor && stride < (UINT64_C(1) << 31))
                stride *= 2;
            atomic_store_explicit(&child->time_sample_mask, stride - 1, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&child->heartbeat_ticks, 1, memory_order_relaxed);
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
    atomic_store_explicit(&child->heartbeat_status,
                          status == 0 ? HEARTBEAT_RUNNING : HEARTBEAT_FAILED,
                          memory_order_relaxed);
}

static bool
peak_fork_activate(void)
{
    int state = atomic_load_explicit(&child->state, memory_order_relaxed);
    if (state == CHILD_IDLE) {
        if (atomic_load_explicit(&child->early, memory_order_relaxed))
            return true;
        if (atomic_compare_exchange_strong_explicit(&child->state, &state, CHILD_ACTIVE,
                                                     memory_order_relaxed, memory_order_relaxed)) {
            state = CHILD_ACTIVE;
            if (heartbeat_interval_us != 0) {
                int saved_errno = errno;
                peak_fork_start_heartbeat();
                errno = saved_errno;
            }
        }
    }
    return state == CHILD_ACTIVE;
}

bool
peak_fork_profile_try_count(size_t hook)
{
    if (child == NULL || hook >= target_count)
        return true;
    uint64_t mask = timing_enabled ?
        atomic_load_explicit(&child->time_sample_mask, memory_order_relaxed) : 0;
    if (timing_enabled && mask == 0)
        return false;
    if (!peak_fork_activate())
        return true;

    _Atomic uint64_t* calls = &peak_fork_counter(hook)->calls;
    if (!timing_enabled) {
        atomic_fetch_add_explicit(calls, 1, memory_order_relaxed);
        return true;
    }

    uint64_t count = atomic_load_explicit(calls, memory_order_relaxed);
    while ((count & mask) != 0) {
        /* One writer per private row unless a signal interrupts this thread.
         * Preserve the next timing sample even if the count changed. */
        if (atomic_compare_exchange_strong_explicit(calls, &count, count + 1,
                                                  memory_order_relaxed, memory_order_relaxed))
            return true;
    }
    return false;
}

bool
peak_fork_profile_enter(size_t hook)
{
    if (child == NULL || hook >= target_count || !peak_fork_activate())
        return false;
    PeakForkCounter* entry = peak_fork_counter(hook);
    uint64_t index = atomic_fetch_add_explicit(&entry->calls, 1, memory_order_relaxed);
    return timing_enabled && (index & atomic_load_explicit(&child->time_sample_mask, memory_order_relaxed)) == 0;
}

void
peak_fork_profile_leave(size_t hook, uint64_t start_ns, uint64_t end_ns)
{
    if (child == NULL || hook >= target_count || start_ns == 0 || start_ns < child->started_ns ||
        end_ns < start_ns ||
        atomic_load_explicit(&child->state, memory_order_relaxed) == CHILD_FINISHED)
        return;
    PeakForkCounter* entry = peak_fork_counter(hook);
    atomic_fetch_add_explicit(&entry->timed_ns, end_ns - start_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&entry->timed_calls, 1, memory_order_release);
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
    peak_fork_number(&out, (uint64_t)child->parent_pid);
    peak_fork_put(&out, '-');
    peak_fork_number(&out, (uint64_t)child->pid);
    peak_fork_put(&out, '-');
    peak_fork_number(&out, child->started_ns);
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
    uint64_t ticks = atomic_load_explicit(&child->heartbeat_ticks, memory_order_relaxed);
    int status = atomic_load_explicit(&child->heartbeat_status, memory_order_relaxed);
    size_t used_rows = peak_fork_used_rows();
    for (size_t i = 0; i < target_count; ++i) {
        /* Acquire timing completions before reading their sums and entry
         * count, so a sampled return cannot exceed the reported calls. */
        uint64_t timed = 0, ns = 0, calls = 0;
        for (size_t row = 0; row <= used_rows; ++row) {
            PeakForkCounter* entry = &peak_fork_counter_row(row)[i];
            timed += atomic_load_explicit(&entry->timed_calls, memory_order_acquire);
            ns += atomic_load_explicit(&entry->timed_ns, memory_order_relaxed);
            calls += atomic_load_explicit(&entry->calls, memory_order_relaxed);
        }
        if (calls == 0)
            continue;
        peak_fork_put(&out, '"');
        for (const char* p = targets[i]; *p != '\0'; ++p) {
            if (*p == '"')
                peak_fork_put(&out, '"');
            peak_fork_put(&out, *p);
        }
        peak_fork_put(&out, '"');
        const uint64_t fields[] = {
            calls,
            timed,
            ns,
            (uint64_t)child->parent_pid,
            (uint64_t)child->pid,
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
    if (child == NULL)
        return;
    if ((pid_t)RAW(SYS_getpid, 0, 0, 0, 0) != child->pid)
        return;
    int state = atomic_exchange_explicit(&child->state, CHILD_FINISHED, memory_order_acq_rel);
    if (state == CHILD_FINISHED || (state == CHILD_IDLE && peak_fork_total_calls() == 0))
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
