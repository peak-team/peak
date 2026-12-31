#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fake_ptrace_errno;
static int fake_ptrace_calls;
static int fake_interrupt_calls;
static int fake_interrupt_timeout;
static int fake_wait_event;
static int fake_running;
static int fake_detach_signal;
static pid_t fake_detach_tid;
static int fake_step_siginfo_code;
static int fake_step_signal;
static int fake_regs_syscall;
static uint64_t fake_regs_pc;
static int fake_single_step_calls;
static pid_t force_echild_tid;
static int force_open_errno;
static int force_short_write;
static int protocol_failure_mode;
static long fake_time_ms, fake_clock_step_ms = 1;
static pid_t waitpid_for_test(pid_t pid, int* status, int options);
static int clock_gettime_for_test(clockid_t clock_id, struct timespec* ts);
static int open_for_test(const char* path, int flags, ...);
static ssize_t pwrite_for_test(int fd, const void* data, size_t bytes, off_t offset);

#define PEAK_DETACH_HELPER_PTRACE_STOP_WAIT_UNIT_TEST 1
#define open open_for_test
#define pwrite pwrite_for_test
#define ptrace ptrace_for_test
#define waitpid waitpid_for_test
#define clock_gettime clock_gettime_for_test
#include "../../src/detach_helper.c"
#undef clock_gettime
#undef waitpid
#undef ptrace
#undef pwrite
#undef open

static int
open_for_test(const char* path, int flags, ...)
{
    size_t length = strlen(path);
    if (force_open_errno && (flags & O_ACCMODE) == O_RDWR &&
        length >= 4 && strcmp(path + length - 4, "/mem") == 0) {
        errno = force_open_errno;
        return -1;
    }
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        int mode = va_arg(args, int);
        va_end(args);
        return open(path, flags, mode);
    }
    return open(path, flags);
}

static ssize_t
pwrite_for_test(int fd, const void* data, size_t bytes, off_t offset)
{
    return pwrite(fd, data, force_short_write && bytes > 1 ? 1 : bytes, offset);
}

long
ptrace_for_test(enum __ptrace_request request, ...)
{
    if (protocol_failure_mode &&
        (request == PTRACE_SEIZE || request == PTRACE_INTERRUPT)) {
        if (request == PTRACE_INTERRUPT)
            fake_clock_step_ms = PEAK_DETACH_HELPER_STOP_TIMEOUT_MS;
        return 0;
    }
    if (request == PTRACE_INTERRUPT) {
        fake_interrupt_calls++;
        if (fake_interrupt_timeout) { errno = ESRCH; return -1; }
        if (fake_running) {
            fake_wait_event = (PEAK_DETACH_PTRACE_EVENT_STOP << 16) |
                (SIGTRAP << 8) | 0x7f;
            return 0;
        }
        errno = fake_ptrace_errno;
        return -1;
    }
    if (fake_step_signal && request == PTRACE_GETSIGINFO) {
        va_list args;
        va_start(args, request);
        (void)va_arg(args, pid_t);
        (void)va_arg(args, void*);
        siginfo_t* info = va_arg(args, siginfo_t*);
        va_end(args);
        memset(info, 0, sizeof(*info));
        info->si_signo = fake_step_signal;
        info->si_code = fake_step_siginfo_code;
        return 0;
    }
    if (fake_regs_pc && request == PTRACE_SINGLESTEP) {
        fake_single_step_calls++;
        fake_regs_pc++;
        fake_wait_event = (SIGTRAP << 8) | 0x7f;
        fake_step_signal = SIGTRAP;
        fake_step_siginfo_code = TRAP_TRACE;
        return 0;
    }
#if defined(__x86_64__) || defined(__amd64__)
    if ((fake_step_signal || fake_regs_syscall || fake_regs_pc) && request == PTRACE_GETREGS) {
        va_list args;
        va_start(args, request);
        (void)va_arg(args, pid_t);
        (void)va_arg(args, void*);
        PeakRegs* regs = va_arg(args, PeakRegs*);
        va_end(args);
        memset(regs, 0, sizeof(*regs));
        regs->rip = fake_regs_pc;
        regs->orig_rax = fake_regs_syscall ? 0 : (uint64_t)-1;
        return 0;
    }
#elif defined(__aarch64__) && PEAK_DETACH_HELPER_PLATFORM_SUPPORTED
    if (fake_regs_pc && request == PTRACE_GETREGSET) {
        va_list args;
        va_start(args, request);
        (void)va_arg(args, pid_t);
        (void)va_arg(args, void*);
        struct iovec* iov = va_arg(args, struct iovec*);
        va_end(args);
        PeakRegs* regs = iov->iov_base;
        memset(regs, 0, sizeof(*regs));
        regs->pc = fake_regs_pc;
        return 0;
    }
#endif
    if (request != PTRACE_DETACH) {
        errno = EINVAL;
        return -1;
    }
    va_list args;
    va_start(args, request);
    fake_detach_tid = va_arg(args, pid_t);
    (void)va_arg(args, void*);
    fake_detach_signal = (int)(intptr_t)va_arg(args, void*);
    va_end(args);
    fake_ptrace_calls++;
    if (fake_ptrace_errno != 0) {
        errno = fake_ptrace_errno;
        return -1;
    }
    return 0;
}

static pid_t
waitpid_for_test(pid_t pid, int* status, int options)
{
    (void)options;
    if (!protocol_failure_mode && pid == force_echild_tid) {
        errno = ECHILD;
        return -1;
    }
    if (!protocol_failure_mode && fake_wait_event != 0) {
        *status = fake_wait_event;
        fake_wait_event = 0;
        return pid;
    }
    return 0;
}

static int
clock_gettime_for_test(clockid_t clock_id, struct timespec* ts)
{
    (void)clock_id;
    fake_time_ms += fake_clock_step_ms;
    ts->tv_sec = fake_time_ms / 1000;
    ts->tv_nsec = (fake_time_ms % 1000) * 1000000;
    return 0;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "failed: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    return 1; \
} } while (0)

static int
test_esrch_running_tracee_is_release_failure(void)
{
    int detail = 0;

    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid = getpid(), .pid = getpid(), .attached = 1};
    fake_ptrace_errno = ESRCH;
    fake_clock_step_ms = PEAK_DETACH_HELPER_STOP_TIMEOUT_MS;
    fake_ptrace_calls = 0;
    CHECK(cleanup_held_threads_or_release_failed(
              PEAK_DETACH_HELPER_STATUS_TIMEOUT, &detail) ==
          PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED);
    CHECK(detail == ETIMEDOUT);
    CHECK(held_thread_count == 1);
    CHECK(fake_interrupt_calls == 1);
    CHECK(fake_ptrace_calls == 0);
    fake_clock_step_ms = 1;
    return 0;
}

static int
test_esrch_exited_tracee_is_released(void)
{
    int detail = 0;

    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) _exit(0);
    CHECK(waitpid(child, NULL, 0) == child);
    force_echild_tid = child;
    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid = child, .pid = child, .attached = 1};
    fake_ptrace_errno = ESRCH;
    CHECK(cleanup_held_threads_or_release_failed(
              PEAK_DETACH_HELPER_STATUS_TIMEOUT, &detail) ==
          PEAK_DETACH_HELPER_STATUS_TIMEOUT);
    CHECK(held_thread_count == 0);
    force_echild_tid = 0;
    return 0;
}

static int
test_normal_detach_releases_tracee(void)
{
    int detail = 0;

    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid = getpid(), .attached = 1,
                                      .stop_valid = 1, .detach_signal = SIGUSR1};
    fake_ptrace_errno = 0;
    CHECK(cleanup_held_threads_or_release_failed(
              PEAK_DETACH_HELPER_STATUS_OK, &detail) ==
          PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(held_thread_count == 0);
    CHECK(fake_detach_signal == SIGUSR1);
    return 0;
}

static int
test_running_tracee_is_stopped_then_released(void)
{
    int detail = -1;
    fake_running = 1;
    fake_ptrace_errno = 0;
    fake_ptrace_calls = fake_interrupt_calls = 0;
    fake_time_ms = 0;
    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid=getpid(), .pid=getpid(), .attached=1};
    CHECK(detach_held_threads(&detail) == PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(held_thread_count == 0);
    CHECK(fake_interrupt_calls == 1 && fake_ptrace_calls == 1);
    CHECK(fake_detach_signal == 0);
    fake_running = 0;
    /* A real delivery stop consumed during cleanup must not be dropped. */
    fake_ptrace_calls = fake_interrupt_calls = 0;
    fake_wait_event = (SIGTRAP << 8) | 0x7f;
    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid=getpid(), .pid=getpid(), .attached=1};
    CHECK(detach_held_threads(&detail) == PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(!held_thread_count && fake_interrupt_calls == 0 && fake_ptrace_calls == 1);
    CHECK(fake_detach_signal == SIGTRAP);
    return 0;
}

static int
test_inflight_step_release(void)
{
    int detail=0;
    const int codes[]={TRAP_TRACE, SI_USER, SI_TKILL, TRAP_BRKPT};
    for (size_t i=0; i<sizeof(codes)/sizeof(codes[0]); ++i) {
        held_thread_count=1;
        held_threads[0]=(PeakHeldThread){
            .tid=getpid(), .pid=getpid(), .attached=1, .stop_valid=1,
            .step_inflight=1, .detach_signal=SIGTRAP,
            .stop_status=(SIGTRAP<<8)|0x7f
        };
        fake_step_signal=SIGTRAP;
        fake_step_siginfo_code=codes[i];
        fake_ptrace_errno=0;
        fake_ptrace_calls=0;
        CHECK(detach_held_threads(&detail)==PEAK_DETACH_HELPER_STATUS_OK);
        CHECK(!held_thread_count && fake_ptrace_calls==1);
        CHECK(fake_detach_signal==(codes[i]==TRAP_TRACE ? 0 : SIGTRAP));
    }
    fake_step_signal=0;
#if defined(__x86_64__) || defined(__amd64__)
    /* An interrupted syscall has no proved completion. Never continue it
     * speculatively or report that the held task has been released. */
    held_thread_count=1;
    held_threads[0]=(PeakHeldThread){
        .tid=getpid(), .pid=getpid(), .attached=1, .stop_valid=1,
        .step_inflight=1, .stop_status=(PEAK_DETACH_PTRACE_EVENT_STOP<<16)|(SIGTRAP<<8)|0x7f
    };
    fake_regs_syscall=1;
    fake_ptrace_calls=0;
    CHECK(detach_held_threads(&detail)==PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR);
    CHECK(held_thread_count==1 && fake_ptrace_calls==0);
    fake_regs_syscall=0;
    held_thread_count=0;
#endif
    return 0;
}

static int
test_seize_exit_discrimination(void)
{
    pid_t child = fork();
    siginfo_t info = {0};
    CHECK(child >= 0);
    if (child == 0) _exit(0);
    CHECK(waitid(P_PID, child, &info, WEXITED | WNOWAIT) == 0);
    CHECK(seize_errno_after_exit_check(getpid(), getpid(), EPERM) == EPERM);
    CHECK(seize_errno_after_exit_check(child, child, EPERM) == ESRCH);
    CHECK(seize_errno_after_exit_check(child, child, EACCES) == EACCES);
    CHECK(waitpid(child, NULL, 0) == child);
    CHECK(seize_errno_after_exit_check(child, child, EPERM) == ESRCH);
    return 0;
}

static int
test_write_permission_before_mutation(void)
{
    const int errors[] = { EACCES, EPERM, EIO };
    volatile unsigned char code[2] = {0x11, 0x22};
    PeakDetachHelperInstruction instruction = {
        .action = PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY,
        .address = (uint64_t)(uintptr_t)code, .size = 2, .bytes = {0x33, 0x44}
    };
    held_thread_count = 0;
    for (size_t i = 0; i < sizeof(errors)/sizeof(errors[0]); ++i) {
        int detail = -1, mutation = -1;
        PeakDetachHelperStatus expected = errors[i] == EIO ?
            PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR :
            PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED;

        force_open_errno = errors[i];
        CHECK(apply_instructions(getpid(), getpid(), &instruction, 1,
                  &detail, &mutation) == expected);
        CHECK(detail == errors[i] && mutation == 0 && code[0] == 0x11 && code[1] == 0x22);
        mutation = 1;
        CHECK(apply_write_instruction(getpid(), &instruction, &detail, &mutation) == expected);
        CHECK(mutation == 1 && code[0] == 0x11 && code[1] == 0x22);
        force_open_errno = 0;
    }

    /* A real writable control. When procfs is unavailable, the forced open
     * error controls above still test the actual apply entry point. */
    int fd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        close(fd);
        int detail = 0, mutation = 0;
        CHECK(apply_instructions(getpid(), getpid(), &instruction, 1,
                  &detail, &mutation) == PEAK_DETACH_HELPER_STATUS_OK);
        CHECK(mutation == 1 && code[0] == 0x33 && code[1] == 0x44);
        code[0] = 0x11; code[1] = 0x22;
        force_short_write = 1;
        mutation = 0;
        CHECK(apply_instructions(getpid(), getpid(), &instruction, 1,
                  &detail, &mutation) == PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR);
        CHECK(detail == EIO && mutation == 1 && code[0] == 0x33 && code[1] == 0x22);
        force_short_write = 0;
    }
    return 0;
}

static int
test_invalid_write_does_not_begin_mutation(void)
{
    PeakDetachHelperInstruction instruction = {
        .action = PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY,
        .address = UINT64_MAX - 1, .size = 2
    };
    int detail = 0, mutation = -1;
    CHECK(apply_instructions(getpid(), getpid(), &instruction, 1, &detail, &mutation) ==
          PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR);
    CHECK(detail == EINVAL && mutation == 0);
    return 0;
}

static int
test_register_mutation_boundary(void)
{
    PeakDetachHelperInstruction instruction = {
        .action = PEAK_DETACH_HELPER_INSTRUCTION_SET_PC,
        .tid = getpid(), .pc = 4096
    };
    int detail = 0, mutation = 0;
    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid=getpid(), .pid=getpid(), .attached=1, .stop_valid=1};
    CHECK(apply_set_pc_instruction(&instruction, &detail, &mutation) != PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(mutation == 0); /* GETREGS denied: nothing was attempted. */
#if defined(__x86_64__) || defined(__amd64__)
    /* The fixture permits GETREGS and refuses SETREGS. A write was attempted,
     * so the caller cannot downgrade the error to a recoverable refusal. */
    fake_step_signal = SIGTRAP;
    CHECK(apply_set_pc_instruction(&instruction, &detail, &mutation) != PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(mutation == 1);
#endif
    return 0;
}

static int
test_step_preserves_initial_delivery_stop(void)
{
#if PEAK_DETACH_HELPER_PLATFORM_SUPPORTED
    const int signals[] = {SIGUSR1, SIGTRAP};
    PeakDetachHelperInstruction instruction = {
        .action = PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE,
        .tid = getpid(), .address = 4096, .size = 1
    };
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        for (int in_range = 0; in_range <= 1; ++in_range) {
            int detail = 0;
            fake_regs_pc = instruction.address + !in_range;
            held_thread_count = 1;
            held_threads[0] = (PeakHeldThread){.tid = getpid(), .pid = getpid(),
                                              .attached = 1};
            fake_wait_event = (signals[i] << 8) | 0x7f;
            CHECK(collect_stop_event(&held_threads[0]) == 1);
            CHECK(apply_single_step_out_of_range_instruction(&instruction, &detail) ==
                  (in_range ? PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR :
                              PEAK_DETACH_HELPER_STATUS_OK));
            CHECK(detail == (in_range ? EINTR : 0));
            CHECK(fake_single_step_calls == 0);
            CHECK(detach_held_threads(&detail) == PEAK_DETACH_HELPER_STATUS_OK);
            CHECK(fake_detach_signal == signals[i]);
        }
    }
#endif
    return 0;
}

static int
test_expired_cleanup_still_releases_stopped_peer(void)
{
    int detail = 0;
    held_thread_count = 2;
    held_threads[0] = (PeakHeldThread){.tid=getpid(), .pid=getpid(), .attached=1};
    held_threads[1] = (PeakHeldThread){.tid=getpid()+1, .pid=getpid(), .attached=1,
                                      .stop_valid=1};
    fake_ptrace_errno = 0;
    fake_running = 0;
    fake_clock_step_ms = PEAK_DETACH_HELPER_STOP_TIMEOUT_MS;
    fake_ptrace_calls = 0;
    /* An unacknowledged interrupt exhausts the cleanup budget; the known
     * stopped peer must still be explicitly released. */
    fake_interrupt_timeout = 1;
    CHECK(detach_held_threads(&detail)==PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR);
    CHECK(held_thread_count==1 && held_threads[0].tid==getpid());
    CHECK(fake_ptrace_calls==1 && fake_detach_tid==getpid()+1);
    fake_interrupt_timeout=0;
    fake_clock_step_ms=1;
    held_thread_count=0;
    return 0;
}

static int
test_stop_release_failure_exits_helper(void)
{
    int pair[2];
    pid_t child;
    int status;
    PeakDetachHelperRequest request = {
        .magic = PEAK_DETACH_HELPER_MAGIC,
        .version = PEAK_DETACH_HELPER_VERSION,
        .command = PEAK_DETACH_HELPER_CMD_STOP,
        .pid = (int32_t)getpid(),
        .controller_tid = 0,
        .instruction_count = 0
    };
    PeakDetachHelperResponse response;
    char trailing;

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int result;
        close(pair[0]);
        protocol_failure_mode = 1;
        fake_ptrace_errno = ESRCH;
        fake_time_ms = 0;
        fake_clock_step_ms = 1;
        result = serve_protocol(pair[1]);
        close(pair[1]);
        _exit(result);
    }
    close(pair[1]);
    CHECK(write_exact(pair[0], &request, sizeof(request)) == 0);
    CHECK(read_exact(pair[0], &response, sizeof(response)) == 1);
    CHECK(response.status == PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED);
    CHECK(response.errno_value == ETIMEDOUT);
    CHECK(read(pair[0], &trailing, 1) == 0);
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 1);
    close(pair[0]);
    return 0;
}

static void
reset_fixture(void)
{
    held_thread_count = 0;
    fake_ptrace_errno = fake_ptrace_calls = fake_interrupt_calls = 0;
    fake_interrupt_timeout = fake_wait_event = fake_running = 0;
    fake_step_signal = fake_step_siginfo_code = fake_regs_syscall = 0;
    fake_regs_pc = 0;
    fake_single_step_calls = 0;
    fake_detach_signal = 0;
    fake_detach_tid = force_echild_tid = 0;
    force_open_errno = force_short_write = protocol_failure_mode = 0;
    fake_time_ms = 0;
    fake_clock_step_ms = 1;
}

int
main(void)
{
    int (*const controls[])(void) = {
        test_esrch_running_tracee_is_release_failure,
        test_esrch_exited_tracee_is_released,
        test_normal_detach_releases_tracee,
        test_running_tracee_is_stopped_then_released,
        test_inflight_step_release,
        test_seize_exit_discrimination,
        test_write_permission_before_mutation,
        test_invalid_write_does_not_begin_mutation,
        test_register_mutation_boundary,
        test_step_preserves_initial_delivery_stop,
        test_expired_cleanup_still_releases_stopped_peer,
        test_stop_release_failure_exits_helper
    };
    for (size_t i = 0; i < sizeof(controls)/sizeof(controls[0]); ++i) {
        reset_fixture();
        if (controls[i]() != 0)
            return 1;
    }
    puts("detach_helper_release_ok");
    return 0;
}
