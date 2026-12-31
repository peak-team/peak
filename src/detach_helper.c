#define _GNU_SOURCE

#include "detach_helper_protocol.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <asm/ptrace.h>
#include <elf.h>
#include <sys/uio.h>
#endif
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/syscall.h>
#if defined(__x86_64__) || defined(__amd64__)
#include <sys/user.h>
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Linux UAPI fixes this event code at 128; older glibc headers may omit it.
 * Keep it private so libc enums and existing header feature checks are intact. */
enum { PEAK_DETACH_PTRACE_EVENT_STOP = 128 };

#define PEAK_DETACH_HELPER_STOP_TIMEOUT_MS 5000L

typedef struct {
    pid_t tid;
    int attached;
    int detach_signal;
    int stop_valid;
    int stop_status;
    pid_t pid;
    int step_inflight;
    uint64_t step_pc;
} PeakHeldThread;

static PeakHeldThread held_threads[PEAK_DETACH_HELPER_MAX_THREADS];
static size_t held_thread_count = 0;

#if defined(PEAK_DETACH_HELPER_ENABLE_TEST_HOOKS)
static int test_stop_retry_injected = 0;

static int
test_env_enabled(const char* name)
{
    const char* value = getenv(name);
    return value != NULL && value[0] != '\0' && strcmp(value, "0") != 0;
}

static int
test_should_inject_stop_snapshot_retry(void)
{
    if (test_stop_retry_injected ||
        !test_env_enabled("G_TEST_PEAK_DETACH_HELPER_STOP_RETRY_ONCE")) {
        return 0;
    }
    test_stop_retry_injected = 1;
    return 1;
}

static void
test_record_stop_snapshot_retry(void)
{
    const char* path = getenv("G_TEST_PEAK_DETACH_HELPER_RETRY_LOG");
    if (path == NULL || path[0] == '\0') {
        return;
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        return;
    }
    const char message[] = "stop_snapshot_retry\n";
    ssize_t ignored = write(fd, message, sizeof(message) - 1u);
    (void)ignored;
    close(fd);
}
#endif

static int
read_exact(int fd, void* buffer, size_t size)
{
    char* cursor = (char*)buffer;
    size_t done = 0;

    while (done < size) {
        ssize_t n = read(fd, cursor + done, size - done);
        if (n == 0) {
            return 0;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        done += (size_t)n;
    }

    return 1;
}

static int
write_exact(int fd, const void* buffer, size_t size)
{
    const char* cursor = (const char*)buffer;
    size_t done = 0;

    while (done < size) {
        ssize_t n = write(fd, cursor + done, size - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        done += (size_t)n;
    }

    return 0;
}

static long
monotonic_milliseconds(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }

    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int wait_for_ptrace_stop(PeakHeldThread* held, long deadline);
static int classify_inflight_step_stop(PeakHeldThread* held);

static int
task_has_exited(pid_t pid, pid_t tid)
{
    return pid > 0 && tid > 0 &&
        syscall(SYS_tgkill, pid, tid, 0) < 0 && errno == ESRCH;
}

/* A consumed wait event belongs to this held record until it is resumed or
 * detached. Never interpret ESRCH alone from ptrace as loss of ownership. */
static int
collect_stop_event(PeakHeldThread* held)
{
    int status = 0;
    pid_t waited = waitpid(held->tid, &status, __WALL | WNOHANG);
    if (waited == held->tid) {
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            held->attached = 0;
            held->stop_valid = 0;
            held->step_inflight = 0;
        } else if (WIFSTOPPED(status)) {
            held->stop_valid = 1;
            held->stop_status = status;
            held->detach_signal = (status >> 16) == PEAK_DETACH_PTRACE_EVENT_STOP
                ? 0 : WSTOPSIG(status);
        }
        return held->stop_valid ? 1 : 0;
    }
    if (waited < 0 && errno == ECHILD) {
        if (task_has_exited(held->pid, held->tid)) {
            held->attached = 0;
            held->stop_valid = 0;
            held->step_inflight = 0;
            return 0;
        }
        errno = ECHILD;
    }
    return waited < 0 ? -1 : 0;
}

static int
release_held_thread(PeakHeldThread* held, long deadline)
{
    if (!held->attached) return 0;
    if (!held->stop_valid) {
        int collected;
        do {
            collected = collect_stop_event(held);
        } while (collected < 0 && errno == EINTR &&
                 monotonic_milliseconds() < deadline);
        if (collected < 0) return -1;
        if (!held->attached) return 0;
        if (!held->stop_valid) {
            /* If a stop is already pending INTERRUPT can return ESRCH.
             * Wait only for this task, then require a consumed stop event. */
            int rc;
            do {
                rc = ptrace(PTRACE_INTERRUPT, held->tid, NULL, NULL);
            } while (rc != 0 && (errno == EINTR || errno == EAGAIN) &&
                     monotonic_milliseconds() < deadline);
            if (rc != 0 && errno != ESRCH) return -1;
            if (wait_for_ptrace_stop(held, deadline) != 0)
                return held->attached ? -1 : 0;
        }
    }

    if (held->step_inflight && classify_inflight_step_stop(held) < 0)
        return -1;

    /* Attempt every already-stopped peer even if the cleanup budget expired.
     * Only a proven exit discharges ownership when DETACH itself fails. */
    for (;;) {
        if (ptrace(PTRACE_DETACH, held->tid, NULL,
                   (void*)(intptr_t)held->detach_signal) == 0) {
            held->attached = 0;
            held->stop_valid = 0;
            held->step_inflight = 0;
            return 0;
        }
        int error = errno;
        if (error == ESRCH) {
            (void)collect_stop_event(held);
            if (!held->attached)
                return 0;
        }
        errno = error;
        if ((error != EINTR && error != EAGAIN) ||
            monotonic_milliseconds() >= deadline)
            return -1;
    }
}

static PeakDetachHelperStatus
detach_held_threads(int* errno_out)
{
    PeakDetachHelperStatus status = PEAK_DETACH_HELPER_STATUS_OK;
    size_t retained_count = 0;
    long deadline = monotonic_milliseconds() + PEAK_DETACH_HELPER_STOP_TIMEOUT_MS;

    if (errno_out != NULL) {
        *errno_out = 0;
    }

    for (size_t i = 0; i < held_thread_count; i++) {
        if (release_held_thread(&held_threads[i], deadline) != 0) {
            if (errno_out != NULL && *errno_out == 0) {
                *errno_out = errno;
            }
            status = PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
            held_threads[retained_count++] = held_threads[i];
        }
    }

    held_thread_count = retained_count;
    return status;
}

static PeakDetachHelperStatus
cleanup_held_threads_or_release_failed(PeakDetachHelperStatus intended_status,
                                       int* errno_out)
{
    int cleanup_errno = 0;
    PeakDetachHelperStatus cleanup_status;

    if (held_thread_count == 0) {
        return intended_status;
    }

    cleanup_status = detach_held_threads(&cleanup_errno);
    if (cleanup_status != PEAK_DETACH_HELPER_STATUS_OK) {
        if (errno_out != NULL && *errno_out == 0) {
            *errno_out = cleanup_errno;
        }
        return PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED;
    }

    return intended_status;
}

static int
stop_snapshot_error_is_retryable(PeakDetachHelperStatus status, int errno_value)
{
    if (status != PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR &&
        status != PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR) {
        return 0;
    }

    return errno_value == ESRCH || errno_value == EAGAIN ||
           errno_value == EINTR || errno_value == EIO;
}

static PeakDetachHelperStatus
cleanup_or_retry_stop_snapshot(PeakDetachHelperStatus intended_status,
                               int* errno_out,
                               long deadline,
                               int* retry_out)
{
    int original_errno = errno_out != NULL ? *errno_out : 0;
    PeakDetachHelperStatus status;

    if (retry_out != NULL) {
        *retry_out = 0;
    }

    status = cleanup_held_threads_or_release_failed(intended_status, errno_out);
    if (status != intended_status) {
        return status;
    }

    if (!stop_snapshot_error_is_retryable(intended_status, original_errno)) {
        return status;
    }

    if (monotonic_milliseconds() >= deadline) {
        if (errno_out != NULL) {
            *errno_out = ETIMEDOUT;
        }
        return PEAK_DETACH_HELPER_STATUS_TIMEOUT;
    }

    if (errno_out != NULL) {
        *errno_out = 0;
    }
    if (retry_out != NULL) {
        *retry_out = 1;
    }
    usleep(1000);
    return PEAK_DETACH_HELPER_STATUS_OK;
}

static int
parse_tid_name(const char* name, pid_t* tid_out)
{
    char* end = NULL;
    long value;

    errno = 0;
    value = strtol(name, &end, 10);
    if (errno != 0 || end == name || *end != '\0' || value <= 0) {
        return -1;
    }

    *tid_out = (pid_t)value;
    return 0;
}

static int
wait_for_ptrace_stop(PeakHeldThread* held, long deadline)
{
    sigset_t sigchld_mask;
    sigemptyset(&sigchld_mask);
    sigaddset(&sigchld_mask, SIGCHLD);

    for (;;) {
        int collected = collect_stop_event(held);
        if (!held->attached) {
            errno = ESRCH;
            return -1;
        }
        if (collected > 0)
            return 0;
        if (collected < 0 && errno != EINTR)
            return -1;

        long remaining_ms = deadline - monotonic_milliseconds();
        if (remaining_ms <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (collected < 0)
            continue;
        struct timespec timeout = {
            .tv_sec = remaining_ms / 1000L,
            .tv_nsec = (remaining_ms % 1000L) * 1000000L
        };
        int signal_number = sigtimedwait(&sigchld_mask, NULL, &timeout);
        if (signal_number == SIGCHLD ||
            (signal_number < 0 && errno == EINTR))
            continue;
        if (signal_number < 0) {
            if (errno == EAGAIN)
                errno = ETIMEDOUT;
            return -1;
        }
    }
}

#if defined(__x86_64__) || defined(__amd64__)
#define PEAK_DETACH_HELPER_PLATFORM_SUPPORTED 1
typedef struct user_regs_struct PeakRegs;

static int
peak_regs_get(pid_t tid, PeakRegs* regs)
{
    return ptrace(PTRACE_GETREGS, tid, NULL, regs);
}

static int
peak_regs_set(pid_t tid, const PeakRegs* regs)
{
    return ptrace(PTRACE_SETREGS, tid, NULL, (void*)regs);
}

static uint64_t
peak_regs_pc(const PeakRegs* regs)
{
    return (uint64_t)regs->rip;
}

static int
peak_regs_set_pc(PeakRegs* regs, uint64_t pc)
{
    regs->rip = pc;
    return 0;
}
#elif defined(__aarch64__) && defined(PTRACE_GETREGSET) && \
    defined(PTRACE_SETREGSET) && defined(NT_PRSTATUS)
#define PEAK_DETACH_HELPER_PLATFORM_SUPPORTED 1
typedef struct user_pt_regs PeakRegs;

static int
peak_regs_get(pid_t tid, PeakRegs* regs)
{
    struct iovec iov;

    memset(regs, 0, sizeof(*regs));
    iov.iov_base = regs;
    iov.iov_len = sizeof(*regs);
    return ptrace(PTRACE_GETREGSET, tid, (void*)NT_PRSTATUS, &iov);
}

static int
peak_regs_set(pid_t tid, const PeakRegs* regs)
{
    struct iovec iov;

    iov.iov_base = (void*)regs;
    iov.iov_len = sizeof(*regs);
    return ptrace(PTRACE_SETREGSET, tid, (void*)NT_PRSTATUS, &iov);
}

static uint64_t
peak_regs_pc(const PeakRegs* regs)
{
    return (uint64_t)regs->pc;
}

static int
peak_regs_set_pc(PeakRegs* regs, uint64_t pc)
{
    regs->pc = pc;
    return 0;
}
#else
#define PEAK_DETACH_HELPER_PLATFORM_SUPPORTED 0
typedef struct {
    int unused;
} PeakRegs;

static int
peak_regs_get(pid_t tid, PeakRegs* regs)
{
    (void)tid;
    (void)regs;
    errno = ENOTSUP;
    return -1;
}

static int
peak_regs_set(pid_t tid, const PeakRegs* regs)
{
    (void)tid;
    (void)regs;
    errno = ENOTSUP;
    return -1;
}

static uint64_t
peak_regs_pc(const PeakRegs* regs)
{
    (void)regs;
    return 0;
}

static int
peak_regs_set_pc(PeakRegs* regs, uint64_t pc)
{
    (void)regs;
    (void)pc;
    errno = ENOTSUP;
    return -1;
}
#endif

static PeakHeldThread*
find_held_thread(pid_t tid)
{
    for (size_t i = 0; i < held_thread_count; i++) {
        if (held_threads[i].tid == tid) {
            return &held_threads[i];
        }
    }
    return NULL;
}

static int
tid_is_held(pid_t tid)
{
    PeakHeldThread* held = find_held_thread(tid);
    return held != NULL && held->attached && held->stop_valid;
}

static PeakDetachHelperStatus
verify_no_unstopped_threads(pid_t pid, pid_t controller_tid, int* errno_out)
{
    char task_path[64];
    DIR* task_dir;

    snprintf(task_path, sizeof(task_path), "/proc/%ld/task", (long)pid);
    task_dir = opendir(task_path);
    if (task_dir == NULL) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
    }

    for (;;) {
        struct dirent* entry;
        pid_t tid;

        errno = 0;
        entry = readdir(task_dir);
        if (entry == NULL) {
            break;
        }

        if (parse_tid_name(entry->d_name, &tid) != 0 ||
            tid == controller_tid) {
            continue;
        }

        if (!tid_is_held(tid)) {
            closedir(task_dir);
            *errno_out = EAGAIN;
            return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }
    }

    if (errno != 0) {
        *errno_out = errno;
        closedir(task_dir);
        return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
    }

    closedir(task_dir);
    return PEAK_DETACH_HELPER_STATUS_OK;
}

static int
send_response(int fd,
              PeakDetachHelperStatus status,
              int errno_value,
              uint32_t thread_count)
{
    PeakDetachHelperResponse response = {
        .magic = PEAK_DETACH_HELPER_MAGIC,
        .version = PEAK_DETACH_HELPER_VERSION,
        .status = (uint32_t)status,
        .thread_count = thread_count,
        .errno_value = errno_value
    };

    return write_exact(fd, &response, sizeof(response));
}

/* Linux ptrace_attach also returns EPERM for a task whose exit_state is
 * already set. A /proc enumeration can see that task until release_task.
 * Only independently proven exit maps to the existing bounded resnapshot
 * path. Permission denial for a live/unreadable task remains terminal. */
static int
seize_errno_after_exit_check(pid_t pid, pid_t tid, int error)
{
    if (error != EPERM || pid <= 0 || tid <= 0) return error;
    if (task_has_exited(pid, tid)) return ESRCH;
    char path[96], line[256];
    snprintf(path, sizeof(path), "/proc/%ld/task/%ld/status", (long)pid, (long)tid);
    FILE* status = fopen(path, "r");
    if (status == NULL) return errno == ENOENT ? ESRCH : error;
    int exited = 0;
    while (fgets(line, sizeof(line), status) != NULL) {
        if (strncmp(line, "State:", 6) == 0) {
            char* state = line + 6;
            while (*state == ' ' || *state == '\t') ++state;
            exited = *state == 'Z' || *state == 'X';
            break;
        }
    }
    fclose(status);
    return exited ? ESRCH : error;
}

static PeakDetachHelperStatus
stop_target_threads(int fd, pid_t pid, pid_t controller_tid, int* errno_out)
{
    char task_path[64];
    PeakDetachHelperThreadSnapshot snapshots[PEAK_DETACH_HELPER_MAX_THREADS];
    uint32_t snapshot_count = 0;
    long deadline =
        monotonic_milliseconds() + PEAK_DETACH_HELPER_STOP_TIMEOUT_MS;

restart_stop_snapshot:
    snapshot_count = 0;
    *errno_out = 0;
    if (cleanup_held_threads_or_release_failed(
            PEAK_DETACH_HELPER_STATUS_OK,
            errno_out) != PEAK_DETACH_HELPER_STATUS_OK) {
        return PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED;
    }

    snprintf(task_path, sizeof(task_path), "/proc/%ld/task", (long)pid);

    for (;;) {
        DIR* task_dir = opendir(task_path);
        if (task_dir == NULL) {
            *errno_out = errno;
            return cleanup_held_threads_or_release_failed(
                errno == EACCES || errno == EPERM ?
                    PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED :
                    PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR, errno_out);
        }

        for (;;) {
            struct dirent* entry;
            pid_t tid;
            PeakDetachHelperThreadSnapshot* snapshot;

            errno = 0;
            entry = readdir(task_dir);
            if (entry == NULL) {
                break;
            }

            if (parse_tid_name(entry->d_name, &tid) != 0 ||
                tid == controller_tid || tid_is_held(tid)) {
                continue;
            }

            if (monotonic_milliseconds() >= deadline) {
                closedir(task_dir);
                *errno_out = ETIMEDOUT;
                return cleanup_held_threads_or_release_failed(
                    PEAK_DETACH_HELPER_STATUS_TIMEOUT, errno_out);
            }
            if (snapshot_count >= PEAK_DETACH_HELPER_MAX_THREADS ||
                held_thread_count >= PEAK_DETACH_HELPER_MAX_THREADS) {
                closedir(task_dir);
                *errno_out = E2BIG;
                return cleanup_held_threads_or_release_failed(
                    PEAK_DETACH_HELPER_STATUS_THREAD_LIMIT,
                    errno_out);
            }

            snapshot = &snapshots[snapshot_count];
            snapshot->tid = tid;
            snapshot->status = PEAK_DETACH_HELPER_THREAD_OK;
            snapshot->pc = 0;

#if defined(PTRACE_SEIZE) && defined(PTRACE_INTERRUPT)
            if (ptrace(PTRACE_SEIZE, tid, NULL, (void*)0) != 0) {
                PeakDetachHelperStatus intended_status;
                *errno_out = seize_errno_after_exit_check(pid, tid, errno);
                closedir(task_dir);
                intended_status = *errno_out == EACCES || *errno_out == EPERM ?
                    PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED :
                    PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
                int retry_snapshot = 0;
                PeakDetachHelperStatus status = cleanup_or_retry_stop_snapshot(
                    intended_status,
                    errno_out,
                    deadline,
                    &retry_snapshot);
                if (retry_snapshot) {
                    goto restart_stop_snapshot;
                }
                return status;
            }

            PeakHeldThread* held_thread = &held_threads[held_thread_count];
            *held_thread = (PeakHeldThread){.tid = tid, .pid = pid, .attached = 1};
            held_thread_count++;

            if (ptrace(PTRACE_INTERRUPT, tid, NULL, NULL) != 0) {
                PeakDetachHelperStatus intended_status;
                *errno_out = errno;
                closedir(task_dir);
                intended_status = *errno_out == EACCES || *errno_out == EPERM ?
                    PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED :
                    PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
                int retry_snapshot = 0;
                PeakDetachHelperStatus status = cleanup_or_retry_stop_snapshot(
                    intended_status,
                    errno_out,
                    deadline,
                    &retry_snapshot);
                if (retry_snapshot) {
                    goto restart_stop_snapshot;
                }
                return status;
            }

            if (wait_for_ptrace_stop(held_thread, deadline) != 0) {
                PeakDetachHelperStatus intended_status;
                *errno_out = errno;
                closedir(task_dir);
                intended_status = *errno_out == ETIMEDOUT ?
                    PEAK_DETACH_HELPER_STATUS_TIMEOUT :
                    PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
                int retry_snapshot = 0;
                PeakDetachHelperStatus status = cleanup_or_retry_stop_snapshot(
                    intended_status,
                    errno_out,
                    deadline,
                    &retry_snapshot);
                if (retry_snapshot) {
                    goto restart_stop_snapshot;
                }
                return status;
            }
#else
            *errno_out = ENOTSUP;
            closedir(task_dir);
            return cleanup_held_threads_or_release_failed(
                PEAK_DETACH_HELPER_STATUS_UNSUPPORTED,
                errno_out);
#endif

            PeakRegs regs;
            if (peak_regs_get(tid, &regs) != 0) {
                *errno_out = errno;
                closedir(task_dir);
                int retry_snapshot = 0;
                PeakDetachHelperStatus status = cleanup_or_retry_stop_snapshot(
                    PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR,
                    errno_out,
                    deadline,
                    &retry_snapshot);
                if (retry_snapshot) {
                    goto restart_stop_snapshot;
                }
                return status;
            }

#if defined(PEAK_DETACH_HELPER_ENABLE_TEST_HOOKS)
            if (test_should_inject_stop_snapshot_retry()) {
                *errno_out = ESRCH;
                closedir(task_dir);
                int retry_snapshot = 0;
                PeakDetachHelperStatus status = cleanup_or_retry_stop_snapshot(
                    PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR,
                    errno_out,
                    deadline,
                    &retry_snapshot);
                if (retry_snapshot) {
                    test_record_stop_snapshot_retry();
                    goto restart_stop_snapshot;
                }
                return status;
            }
#endif

            snapshot->pc = peak_regs_pc(&regs);
            snapshot_count++;
        }

        if (errno != 0) {
            *errno_out = errno;
            closedir(task_dir);
            return cleanup_held_threads_or_release_failed(
                PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR,
                errno_out);
        }

        closedir(task_dir);

        PeakDetachHelperStatus verify_status =
            verify_no_unstopped_threads(pid, controller_tid, errno_out);
        if (verify_status == PEAK_DETACH_HELPER_STATUS_OK) {
            break;
        }
        if (verify_status == PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR &&
            *errno_out == EAGAIN) {
            if (monotonic_milliseconds() >= deadline) {
                *errno_out = ETIMEDOUT;
                return cleanup_held_threads_or_release_failed(
                    PEAK_DETACH_HELPER_STATUS_TIMEOUT,
                    errno_out);
            }
            usleep(1000);
            continue;
        }
        return cleanup_held_threads_or_release_failed(verify_status,
                                                      errno_out);
    }

    if (send_response(fd,
                      PEAK_DETACH_HELPER_STATUS_OK,
                      *errno_out,
                      snapshot_count) != 0 ||
        write_exact(fd, snapshots, sizeof(snapshots[0]) * snapshot_count) != 0) {
        *errno_out = errno;
        return cleanup_held_threads_or_release_failed(
            PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
            errno_out);
    }

    return PEAK_DETACH_HELPER_STATUS_OK;
}

static ssize_t
write_memory_via_proc_mem(pid_t pid, uint64_t address, const uint8_t* bytes,
                          size_t size, int* write_started)
{
    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
    int fd = open(mem_path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;

    /* Opening alone cannot mutate bytes. Record actual write attempts, not
     * a preceding permission check whose result could already be stale. */
    *write_started = 1;
    ssize_t written = pwrite(fd, bytes, size, (off_t)address);
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return written;
}

static pid_t
stopped_tracee_tid(void)
{
    for (size_t i = 0; i < held_thread_count; ++i)
        if (held_threads[i].attached && held_threads[i].stop_valid)
            return held_threads[i].tid;
    return 0;
}

static int
write_memory_via_ptrace(uint64_t address,
                        const uint8_t* bytes,
                        size_t size, int* write_started)
{
    pid_t tid = stopped_tracee_tid();
    if (tid == 0) {
        errno = ESRCH;
        return -1;
    }
    size_t word_size = sizeof(long);
    uint64_t start = address;
    uint64_t end = address + size;

    for (uint64_t cursor = start; cursor < end;) {
        uint64_t aligned = cursor & ~(uint64_t)(word_size - 1);
        size_t offset = (size_t)(cursor - aligned);
        size_t chunk = word_size - offset;
        if (chunk > end - cursor) {
            chunk = (size_t)(end - cursor);
        }

        errno = 0;
        long word = ptrace(PTRACE_PEEKTEXT, tid, (void*)(uintptr_t)aligned, NULL);
        if (word == -1 && errno != 0) {
            return -1;
        }

        uint8_t word_bytes[sizeof(long)];
        memcpy(word_bytes, &word, sizeof(word_bytes));
        memcpy(word_bytes + offset, bytes + (cursor - start), chunk);
        memcpy(&word, word_bytes, sizeof(word));

        *write_started = 1;
        if (ptrace(PTRACE_POKETEXT, tid, (void*)(uintptr_t)aligned,
                   (void*)word) != 0) {
            return -1;
        }

        cursor += chunk;
    }

    return 0;
}

static int
write_tracee_memory(pid_t pid,
                    uint64_t address,
                    const uint8_t* bytes,
                    size_t size,
                    int* write_started)
{
    if (size == 0 || size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES) {
        errno = EINVAL;
        return -1;
    }

    ssize_t written = write_memory_via_proc_mem(pid, address, bytes, size, write_started);
    if (written == (ssize_t)size)
        return 0;
    if (written > 0) {
        /* Do not try to repair a partly written instruction using a second
         * mechanism. The transaction has an uncertain physical result. */
        errno = EIO;
        return -1;
    }
    if (written == 0) errno = EIO;
    if (held_thread_count == 0)
        return -1;
    return write_memory_via_ptrace(address, bytes, size, write_started);
}

static int
read_memory_via_proc_mem(pid_t pid,
                         uint64_t address,
                         uint8_t* bytes,
                         size_t size)
{
    char mem_path[64];
    int fd;
    ssize_t nread;

    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long)pid);
    fd = open(mem_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    nread = pread(fd, bytes, size, (off_t)address);
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;

    if (nread < 0 || (size_t)nread != size) {
        if (nread >= 0) {
            errno = EIO;
        }
        return -1;
    }

    return 0;
}

static int
read_memory_via_ptrace(uint64_t address, uint8_t* bytes, size_t size)
{
    pid_t tid = stopped_tracee_tid();
    if (tid == 0) {
        errno = ESRCH;
        return -1;
    }
    size_t word_size = sizeof(long);
    uint64_t start = address;
    uint64_t end = address + size;

    for (uint64_t cursor = start; cursor < end;) {
        uint64_t aligned = cursor & ~(uint64_t)(word_size - 1);
        size_t offset = (size_t)(cursor - aligned);
        size_t chunk = word_size - offset;
        if (chunk > end - cursor) {
            chunk = (size_t)(end - cursor);
        }

        errno = 0;
        long word = ptrace(PTRACE_PEEKTEXT, tid, (void*)(uintptr_t)aligned, NULL);
        if (word == -1 && errno != 0) {
            return -1;
        }

        uint8_t word_bytes[sizeof(long)];
        memcpy(word_bytes, &word, sizeof(word_bytes));
        memcpy(bytes + (cursor - start), word_bytes + offset, chunk);

        cursor += chunk;
    }

    return 0;
}

static int
read_tracee_memory(pid_t pid, uint64_t address, uint8_t* bytes, size_t size)
{
    if (size == 0 || size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES) {
        errno = EINVAL;
        return -1;
    }

    if (read_memory_via_proc_mem(pid, address, bytes, size) == 0) {
        return 0;
    }

    return read_memory_via_ptrace(address, bytes, size);
}

/* Return 1 for a proved completed single step, 0 for a real delivery or
 * interrupted stop, and -1 when the stop cannot be classified. The current
 * step's PC distinguishes a syscall-completion trap from an application
 * breakpoint on x86. Never resume arbitrary code to manufacture a stop. */
static int
completed_step_stop(PeakHeldThread* held)
{
    if (!held->stop_valid) { errno = EPROTO; return -1; }
    if ((held->stop_status >> 16) != 0 || held->detach_signal != SIGTRAP)
        return 0;
    siginfo_t info;
    if (ptrace(PTRACE_GETSIGINFO, held->tid, NULL, &info) != 0)
        return -1;
    if (info.si_signo != SIGTRAP) { errno = EPROTO; return -1; }
    int complete = info.si_code == TRAP_TRACE;
#if defined(__x86_64__) || defined(__amd64__)
    if (!complete && info.si_code == TRAP_BRKPT) {
        PeakRegs regs;
        uint8_t opcode[2];
        if (peak_regs_get(held->tid, &regs) != 0) return -1;
        if ((int64_t)regs.orig_rax >= 0 && regs.rip >= 2 &&
            regs.rip - 2 == held->step_pc) {
            if (read_tracee_memory(held->pid, held->step_pc, opcode, sizeof(opcode)) != 0)
                return -1;
            complete = opcode[0] == 0x0f && opcode[1] == 0x05;
        }
    }
#endif
    if (complete) {
        held->step_inflight = 0;
        held->detach_signal = 0;
    }
    return complete;
}

static int
classify_inflight_step_stop(PeakHeldThread* held)
{
    int completed = completed_step_stop(held);
    if (completed != 0) return completed < 0 ? -1 : 0;
    unsigned event = (unsigned)held->stop_status >> 16;
    if (event != 0 && event != PEAK_DETACH_PTRACE_EVENT_STOP) {
        errno = EPROTO;
        return -1;
    }
#if defined(__x86_64__) || defined(__amd64__)
    /* DETACH releases an ordinary stopped instruction and clears step state.
     * An interrupted syscall may still carry restart work; without a proved
     * completion, fail closed rather than PTRACE_CONT through user code. */
    PeakRegs regs;
    if (peak_regs_get(held->tid, &regs) != 0) return -1;
    if ((int64_t)regs.orig_rax != -1) { errno = EPROTO; return -1; }
#endif
    /* Preserve genuine signal-delivery stops, or DETACH(0) for a kernel
     * PTRACE_EVENT_STOP. No real application SIGTRAP is swallowed here. */
    return 0;
}

static int
verify_tracee_memory(pid_t pid,
                     uint64_t address,
                     const uint8_t* expected,
                     size_t size)
{
    uint8_t actual[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];

    if (read_tracee_memory(pid, address, actual, size) != 0) {
        return -1;
    }

    if (memcmp(actual, expected, size) != 0) {
        errno = EIO;
        return -1;
    }

    return 0;
}

static int
pc_in_range(uint64_t pc, uint64_t address, uint32_t size)
{
    uint64_t finish;

    if (address == 0 || size == 0) {
        return 0;
    }
    finish = address + (uint64_t)size;
    if (finish <= address) {
        return 0;
    }

    return pc >= address && pc < finish;
}

static PeakDetachHelperStatus
validate_instruction(const PeakDetachHelperInstruction* instruction,
                     int* errno_out)
{
    if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_SET_PC) {
        PeakHeldThread* held_thread = find_held_thread((pid_t)instruction->tid);
        PeakRegs regs;

        if (held_thread == NULL || !held_thread->attached || !held_thread->stop_valid) {
            *errno_out = ESRCH;
            return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }
        if (peak_regs_get(held_thread->tid, &regs) != 0) {
            *errno_out = errno;
            return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
        }
        if (peak_regs_set_pc(&regs, instruction->pc) != 0) {
            *errno_out = errno;
            return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
        }
        return PEAK_DETACH_HELPER_STATUS_OK;
    }

    if (instruction->action ==
        PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE) {
        PeakHeldThread* held_thread = find_held_thread((pid_t)instruction->tid);

        if (held_thread == NULL || !held_thread->attached || !held_thread->stop_valid) {
            *errno_out = ESRCH;
            return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }
        if (instruction->address == 0 ||
            instruction->size == 0 ||
            instruction->size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
            instruction->address + (uint64_t)instruction->size <=
                instruction->address) {
            *errno_out = EINVAL;
            return PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR;
        }
        return PEAK_DETACH_HELPER_STATUS_OK;
    }

    if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY) {
        if (instruction->address == 0 ||
            instruction->size == 0 ||
            instruction->size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
            instruction->size > UINT64_MAX - instruction->address) {
            *errno_out = EINVAL;
            return PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR;
        }
        return PEAK_DETACH_HELPER_STATUS_OK;
    }

    *errno_out = EINVAL;
    return PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR;
}

static PeakDetachHelperStatus
apply_single_step_out_of_range_instruction(
    const PeakDetachHelperInstruction* instruction,
    int* errno_out)
{
    PeakHeldThread* held_thread = find_held_thread((pid_t)instruction->tid);
    PeakRegs regs;
    uint32_t max_steps = instruction->size + 4u;

    if (held_thread == NULL || !held_thread->attached || !held_thread->stop_valid) {
        *errno_out = ESRCH;
        return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
    }
    if (max_steps < 8u) {
        max_steps = 8u;
    }

    for (uint32_t step = 0; step < max_steps; step++) {
        uint64_t pc;

        if (peak_regs_get(held_thread->tid, &regs) != 0) {
            *errno_out = errno;
            return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
        }
        pc = peak_regs_pc(&regs);
        if (!pc_in_range(pc, instruction->address, instruction->size)) {
            return PEAK_DETACH_HELPER_STATUS_OK;
        }

        /* A step with signal zero would suppress this delivery. Let cleanup
         * detach from the original stop and deliver the signal there. */
        if (held_thread->detach_signal != 0) {
            *errno_out = EINTR;
            return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }

        if (ptrace(PTRACE_SINGLESTEP, held_thread->tid, NULL, NULL) != 0) {
            *errno_out = errno;
            return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }
        held_thread->stop_valid = 0;
        held_thread->step_inflight = 1;
        held_thread->step_pc = pc;
        if (wait_for_ptrace_stop(held_thread,
                monotonic_milliseconds() + PEAK_DETACH_HELPER_STOP_TIMEOUT_MS) != 0) {
            *errno_out = errno;
            return *errno_out == ETIMEDOUT
                ? PEAK_DETACH_HELPER_STATUS_TIMEOUT
                : PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }
        int complete = completed_step_stop(held_thread);
        if (complete != 1) {
            *errno_out = complete < 0 ? errno : EINTR;
            return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
        }
    }

    if (peak_regs_get(held_thread->tid, &regs) != 0) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
    }
    if (pc_in_range(peak_regs_pc(&regs), instruction->address, instruction->size)) {
        *errno_out = ETIMEDOUT;
        return PEAK_DETACH_HELPER_STATUS_TIMEOUT;
    }

    return PEAK_DETACH_HELPER_STATUS_OK;
}

static PeakDetachHelperStatus
apply_write_instruction(pid_t pid,
                        const PeakDetachHelperInstruction* instruction,
                        int* errno_out,
                        int* mutation_started_out)
{
    int write_started = 0;
    int result = write_tracee_memory(pid, instruction->address,
                                    instruction->bytes, instruction->size,
                                    &write_started);
    if (write_started && mutation_started_out != NULL)
        *mutation_started_out = 1;
    if (result != 0) {
        *errno_out = errno;
        return !write_started && (errno == EACCES || errno == EPERM) ?
            PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED :
            PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
    }
    if (verify_tracee_memory(pid, instruction->address, instruction->bytes,
                             instruction->size) != 0) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
    }
    return PEAK_DETACH_HELPER_STATUS_OK;
}

static PeakDetachHelperStatus
apply_set_pc_instruction(const PeakDetachHelperInstruction* instruction,
                         int* errno_out, int* mutation_started_out)
{
    PeakHeldThread* held_thread = find_held_thread((pid_t)instruction->tid);
    PeakRegs regs;

    if (held_thread == NULL || !held_thread->attached || !held_thread->stop_valid) {
        *errno_out = ESRCH;
        return PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR;
    }

    if (peak_regs_get(held_thread->tid, &regs) != 0) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
    }
    if (peak_regs_set_pc(&regs, instruction->pc) != 0) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
    }
    if (mutation_started_out != NULL)
        *mutation_started_out = 1;
    if (peak_regs_set(held_thread->tid, &regs) != 0) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
    }
    if (peak_regs_get(held_thread->tid, &regs) != 0) {
        *errno_out = errno;
        return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
    }
    if (peak_regs_pc(&regs) != instruction->pc) {
        *errno_out = EIO;
        return PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR;
    }

    return PEAK_DETACH_HELPER_STATUS_OK;
}

static PeakDetachHelperStatus
apply_instructions(pid_t pid,
                   pid_t controller_tid,
                   const PeakDetachHelperInstruction* instructions,
                   uint32_t instruction_count,
                   int* errno_out,
                   int* mutation_started_out)
{
    *errno_out = 0;
    if (mutation_started_out != NULL) {
        *mutation_started_out = 0;
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        const PeakDetachHelperInstruction* instruction = &instructions[i];
        PeakDetachHelperStatus status =
            validate_instruction(instruction, errno_out);
        if (status != PEAK_DETACH_HELPER_STATUS_OK) {
            return status;
        }
    }

    PeakDetachHelperStatus verify_status =
        verify_no_unstopped_threads(pid, controller_tid, errno_out);
    if (verify_status != PEAK_DETACH_HELPER_STATUS_OK) {
        return verify_status;
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        const PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action ==
            PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE) {
            PeakDetachHelperStatus status =
                apply_single_step_out_of_range_instruction(instruction,
                                                           errno_out);
            if (status != PEAK_DETACH_HELPER_STATUS_OK) {
                return status;
            }
        }
    }

    verify_status = verify_no_unstopped_threads(pid, controller_tid, errno_out);
    if (verify_status != PEAK_DETACH_HELPER_STATUS_OK) {
        return verify_status;
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        const PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY) {
            PeakDetachHelperStatus status =
                apply_write_instruction(pid, instruction, errno_out,
                                        mutation_started_out);
            if (status != PEAK_DETACH_HELPER_STATUS_OK) {
                return status;
            }
        }
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        const PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_SET_PC) {
            PeakDetachHelperStatus status =
                apply_set_pc_instruction(instruction, errno_out,
                                         mutation_started_out);
            if (status != PEAK_DETACH_HELPER_STATUS_OK) {
                return status;
            }
        }
    }

    return PEAK_DETACH_HELPER_STATUS_OK;
}

static int
serve_protocol(int fd)
{
    pid_t bound_pid = 0;

    for (;;) {
        PeakDetachHelperRequest request;
        int read_status = read_exact(fd, &request, sizeof(request));
        int errno_value = 0;

        if (read_status == 0) {
            (void)detach_held_threads(NULL);
            return 0;
        }
        if (read_status < 0) {
            (void)detach_held_threads(NULL);
            return 1;
        }

        if (request.magic != PEAK_DETACH_HELPER_MAGIC ||
            request.version != PEAK_DETACH_HELPER_VERSION) {
            (void)send_response(fd,
                                PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                EPROTO,
                                0);
            (void)detach_held_threads(NULL);
            return 1;
        }

        if (bound_pid == 0) {
            bound_pid = (pid_t)request.pid;
        } else if ((pid_t)request.pid != bound_pid) {
            (void)send_response(fd,
                                PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                EPERM,
                                0);
            (void)detach_held_threads(NULL);
            return 1;
        }

        if (request.command == PEAK_DETACH_HELPER_CMD_STOP) {
            if (request.instruction_count != 0) {
                (void)send_response(fd,
                                    PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                    EPROTO,
                                    0);
                (void)detach_held_threads(NULL);
                return 1;
            }
            PeakDetachHelperStatus status =
                stop_target_threads(fd,
                                    (pid_t)request.pid,
                                    (pid_t)request.controller_tid,
                                    &errno_value);
            if (status != PEAK_DETACH_HELPER_STATUS_OK) {
                (void)send_response(fd, status, errno_value, 0);
                /* Exiting the tracer releases a live tracee that could not
                 * be detached. The parent treats RELEASE_FAILED as fatal. */
                if (status == PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED) {
                    return 1;
                }
            }
        } else if (request.command == PEAK_DETACH_HELPER_CMD_EVACUATE) {
            PeakDetachHelperInstruction instructions[PEAK_DETACH_HELPER_MAX_INSTRUCTIONS];
            PeakDetachHelperStatus status;
            int mutation_started = 0;

            if (request.instruction_count > PEAK_DETACH_HELPER_MAX_INSTRUCTIONS ||
                read_exact(fd,
                           instructions,
                           sizeof(instructions[0]) * request.instruction_count) != 1) {
                (void)detach_held_threads(NULL);
                (void)send_response(fd,
                                    PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                    EPROTO,
                                    0);
                return 1;
            }

            status = apply_instructions((pid_t)request.pid,
                                        (pid_t)request.controller_tid,
                                        instructions,
                                        request.instruction_count,
                                        &errno_value,
                                        &mutation_started);
            if (status != PEAK_DETACH_HELPER_STATUS_OK) {
                if (mutation_started) {
                    status = PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED;
                } else {
                    status = cleanup_held_threads_or_release_failed(status,
                                                                    &errno_value);
                }
            }
            (void)send_response(fd, status, errno_value, 0);
            if (status == PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED) {
                return 1;
            }
        } else if (request.command == PEAK_DETACH_HELPER_CMD_RESUME) {
            if (request.instruction_count != 0) {
                (void)detach_held_threads(NULL);
                (void)send_response(fd,
                                    PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                    EPROTO,
                                    0);
                return 1;
            }
            PeakDetachHelperStatus detach_status =
                detach_held_threads(&errno_value);
            (void)send_response(fd, detach_status, errno_value, 0);
        } else if (request.command == PEAK_DETACH_HELPER_CMD_SHUTDOWN) {
            if (request.instruction_count != 0) {
                (void)send_response(fd,
                                    PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                    EPROTO,
                                    0);
                (void)detach_held_threads(NULL);
                return 1;
            }
            PeakDetachHelperStatus detach_status =
                detach_held_threads(&errno_value);
            (void)send_response(fd, detach_status, errno_value, 0);
            return detach_status == PEAK_DETACH_HELPER_STATUS_OK ? 0 : 1;
        } else {
            (void)detach_held_threads(NULL);
            (void)send_response(fd,
                                PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR,
                                EINVAL,
                                0);
            return 1;
        }
    }
}

#if !defined(PEAK_DETACH_HELPER_PTRACE_STOP_WAIT_UNIT_TEST)
int
main(int argc, char** argv)
{
    sigset_t empty_mask;
    sigset_t sigchld_mask;
    struct sigaction sigchld_action;

    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&empty_mask);
    sigprocmask(SIG_SETMASK, &empty_mask, NULL);

    memset(&sigchld_action, 0, sizeof(sigchld_action));
    sigchld_action.sa_handler = SIG_DFL;
    sigemptyset(&sigchld_action.sa_mask);
    if (sigaction(SIGCHLD, &sigchld_action, NULL) != 0) {
        return 1;
    }
    sigemptyset(&sigchld_mask);
    sigaddset(&sigchld_mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &sigchld_mask, NULL) != 0) {
        return 1;
    }

    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
        puts("peak_detach_helper_self_test_ok");
        return 0;
    }

#if !defined(__linux__) || !PEAK_DETACH_HELPER_PLATFORM_SUPPORTED
    (void)argc;
    (void)argv;
    fprintf(stderr, "peak_detach_helper: unsupported platform\n");
    return 2;
#else
    if (argc != 2) {
        fprintf(stderr, "usage: peak_detach_helper <protocol-fd>\n");
        return 2;
    }

    char* end = NULL;
    long fd = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || fd < 0) {
        fprintf(stderr, "peak_detach_helper: invalid protocol fd\n");
        return 2;
    }

#ifdef SYS_close_range
    /* Also cover launchers built on libc without spawn closefrom actions. */
    if (fd == 3)
        (void)syscall(SYS_close_range, 4U, ~0U, 0U);
#endif
    if (send_response((int)fd, PEAK_DETACH_HELPER_STATUS_OK, 0, 0) != 0) {
        return 1;
    }

    return serve_protocol((int)fd);
#endif
}
#endif
