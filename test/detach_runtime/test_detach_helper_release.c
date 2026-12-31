#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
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
static int fake_wait_event;
static int fake_running;
static int fake_detach_signal;
static int fake_step_siginfo_code;
static int fake_step_signal;
static int protocol_failure_mode;
static long fake_time_ms;
static pid_t waitpid_for_test(pid_t pid, int* status, int options);
static int clock_gettime_for_test(clockid_t clock_id, struct timespec* ts);

#define PEAK_DETACH_HELPER_PTRACE_STOP_WAIT_UNIT_TEST 1
#define PEAK_DETACH_HELPER_ENABLE_TEST_HOOKS 1
#define ptrace ptrace_for_test
#define waitpid waitpid_for_test
#define clock_gettime clock_gettime_for_test
#include "../../src/detach_helper.c"
#undef clock_gettime
#undef waitpid
#undef ptrace

long
ptrace_for_test(enum __ptrace_request request, ...)
{
    if (protocol_failure_mode &&
        (request == PTRACE_SEIZE || request == PTRACE_INTERRUPT)) {
        return 0;
    }
    if (request == PTRACE_INTERRUPT) {
        fake_interrupt_calls++;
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
#if defined(__x86_64__) || defined(__amd64__)
    if (fake_step_signal && request == PTRACE_GETREGS) {
        va_list args;
        va_start(args, request);
        (void)va_arg(args, pid_t);
        (void)va_arg(args, void*);
        PeakRegs* regs = va_arg(args, PeakRegs*);
        va_end(args);
        memset(regs, 0, sizeof(*regs));
        regs->orig_rax = (uint64_t)-1; /* ordinary application instruction */
        return 0;
    }
#endif
    if (request != PTRACE_DETACH) {
        errno = EINVAL;
        return -1;
    }
    va_list args;
    va_start(args, request);
    (void)va_arg(args, pid_t);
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
    if (!protocol_failure_mode && pid == 99999999) {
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
    fake_time_ms += 10000;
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
    held_threads[0] = (PeakHeldThread){.tid = getpid(), .attached = 1};
    fake_ptrace_errno = ESRCH;
    fake_ptrace_calls = 0;
    CHECK(cleanup_held_threads_or_release_failed(
              PEAK_DETACH_HELPER_STATUS_TIMEOUT, &detail) ==
          PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED);
    CHECK(detail == ETIMEDOUT);
    CHECK(held_thread_count == 1);
    CHECK(fake_interrupt_calls == 1);
    CHECK(fake_ptrace_calls == 0);
    return 0;
}

static int
test_esrch_exited_tracee_is_released(void)
{
    int detail = 0;

    held_thread_count = 1;
    held_threads[0] = (PeakHeldThread){.tid = 99999999, .attached = 1};
    fake_ptrace_errno = ESRCH;
    CHECK(cleanup_held_threads_or_release_failed(
              PEAK_DETACH_HELPER_STATUS_TIMEOUT, &detail) ==
          PEAK_DETACH_HELPER_STATUS_TIMEOUT);
    CHECK(held_thread_count == 0);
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
    size_t retained = 1;
    fake_running = 1;
    fake_ptrace_errno = 0;
    fake_ptrace_calls = fake_interrupt_calls = 0;
    fake_time_ms = 0;
    CHECK(peak_detach_helper_test_release_running(getpid(), &detail, &retained) ==
          PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(retained == 0);
    CHECK(fake_interrupt_calls == 1 && fake_ptrace_calls == 1);
    CHECK(fake_detach_signal == 0);
    fake_running = 0;
    /* A real delivery stop consumed during cleanup must not be dropped. */
    fake_ptrace_calls = fake_interrupt_calls = 0;
    fake_wait_event = (SIGTRAP << 8) | 0x7f;
    CHECK(peak_detach_helper_test_release_running(getpid(), &detail, &retained) ==
          PEAK_DETACH_HELPER_STATUS_OK);
    CHECK(retained == 0 && fake_interrupt_calls == 0 && fake_ptrace_calls == 1);
    CHECK(fake_detach_signal == SIGTRAP);
    return 0;
}

static int
test_inflight_step_release(void)
{
    int detail=0;
    const int codes[]={TRAP_TRACE, SI_USER};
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
    CHECK(peak_detach_helper_test_seize_errno(getpid(), getpid(), EPERM) == EPERM);
    CHECK(peak_detach_helper_test_seize_errno(child, child, EPERM) == ESRCH);
    CHECK(peak_detach_helper_test_seize_errno(child, child, EACCES) == EACCES);
    CHECK(waitpid(child, NULL, 0) == child);
    CHECK(peak_detach_helper_test_seize_errno(child, child, EPERM) == ESRCH);
    return 0;
}

static int
test_write_permission_before_mutation(void)
{
    const int errors[] = { EACCES, EPERM, EIO };
    for (size_t i = 0; i < sizeof(errors)/sizeof(errors[0]); ++i) {
        int detail = -1, mutation = -1;
        PeakDetachHelperStatus expected = errors[i] == EIO ?
            PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR :
            PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED;
        CHECK(peak_detach_helper_test_apply_denied_write(getpid(), errors[i],
                    &detail, &mutation) == expected);
        CHECK(detail == errors[i] && mutation == 0);
        CHECK(peak_detach_helper_test_preflight_write_memory(getpid(), 1, 1,
                    errors[i], &detail) == PEAK_DETACH_HELPER_STATUS_OK);
        CHECK(peak_detach_helper_test_preflight_write_memory(getpid(), 0, 0,
                    errors[i], &detail) == PEAK_DETACH_HELPER_STATUS_OK);

        volatile unsigned char byte = 0x11;
        PeakDetachHelperInstruction instruction = {
            .action = PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY,
            .address = (uint64_t)(uintptr_t)&byte, .size = 1, .bytes = {0x22}
        };
        held_thread_count = 0;
        test_preflight_open_errno = errors[i];
        mutation = 0;
        CHECK(apply_write_instruction(getpid(), &instruction, &detail, &mutation) == expected);
        CHECK(mutation == 0 && detail == errors[i] && byte == 0x11);
        mutation = 1;
        CHECK(apply_write_instruction(getpid(), &instruction, &detail, &mutation) == expected);
        CHECK(mutation == 1 && byte == 0x11);
        test_preflight_open_errno = 0;
    }
    volatile unsigned char byte = 0x11;
    PeakDetachHelperInstruction instruction = {
        .action = PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY,
        .address = (uint64_t)(uintptr_t)&byte, .size = 1, .bytes = {0x22}
    };
    int fd = open_tracee_memory_rw(getpid());
    if (fd >= 0) {
        close(fd);
        int detail = 0, mutation = 0;
        CHECK(apply_instructions(getpid(), getpid(), &instruction, 1,
                  &detail, &mutation) == PEAK_DETACH_HELPER_STATUS_OK);
        CHECK(mutation == 1 && byte == 0x22);
        instruction.address = 1;
        mutation = 0;
        CHECK(apply_write_instruction(getpid(), &instruction, &detail, &mutation) !=
              PEAK_DETACH_HELPER_STATUS_OK);
        CHECK(mutation == 1);
    }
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

int
main(void)
{
    if (test_esrch_running_tracee_is_release_failure() != 0 ||
        test_esrch_exited_tracee_is_released() != 0 ||
        test_normal_detach_releases_tracee() != 0 ||
        test_running_tracee_is_stopped_then_released() != 0 ||
        test_inflight_step_release() != 0 ||
        test_seize_exit_discrimination() != 0 ||
        test_write_permission_before_mutation() != 0 ||
        test_stop_release_failure_exits_helper() != 0) {
        return 1;
    }
    puts("detach_helper_release_ok");
    return 0;
}
