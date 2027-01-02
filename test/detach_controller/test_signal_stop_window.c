/* Real receipt-backed STOP, tested independently of Gum entry installation.
 * The only test seam observes a real temporary breakpoint write. */
#define _GNU_SOURCE
#include "detach_controller.h"
#include "detach_helper_protocol.h"

#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <ucontext.h>

extern gboolean peak_detach_controller_test_signal_window(
    gboolean (*body)(const PeakDetachHelperThreadSnapshot*, uint32_t, void*),
    void*);
extern gboolean peak_detach_controller_test_signal_effect(
    long, int, uintptr_t, size_t, uintptr_t*, gboolean*);

static atomic_int tid, ready, running = 1, usr1_count, trap_count, trap_code, trap_mask_ok;
static _Atomic uint64_t original_mask;
static uint64_t final_mask;
static int mode, effects, fatal_witness_fd = -1;
static pthread_t peer;
enum { NORMAL, EVACUATE, FOREIGN_TRAP, BLOCKED_TRAP, CANCEL,
       MASK_DENIED_INITIAL, MASK_DENIED_LATE, MASK_REQUIRES_READBACK,
       TRAP_ONSTACK, TRAP_RESET, TRAP_IGNORE };
static unsigned char trap_stack[65536] __attribute__((aligned(16)));
static volatile sig_atomic_t trap_used_altstack;

extern const unsigned char peak_mask_spin_begin[], peak_mask_spin_end[];
extern void peak_mask_spin(atomic_int* flag, atomic_int* entered);

/* Keep the sampled range independent of compiler-generated prologues. */
asm(".pushsection .text\n"
    ".p2align 4\n"
    ".global peak_mask_spin\n"
    ".type peak_mask_spin,%function\n"
    ".global peak_mask_spin_begin\n"
    ".global peak_mask_spin_end\n"
    "peak_mask_spin:\n"
    "peak_mask_spin_begin:\n"
#if defined(__x86_64__)
    "movl $1,(%rsi)\n"
    "1: cmpl $0,(%rdi)\n"
    "jne 1b\n"
#elif defined(__aarch64__)
    "mov w2,#1\n"
    "stlr w2,[x1]\n"
    "1: ldar w2,[x0]\n"
    "cbnz w2,1b\n"
#else
#error unsupported architecture
#endif
    "peak_mask_spin_end: ret\n"
    ".size peak_mask_spin,.-peak_mask_spin\n"
    ".popsection\n");

static int read_mask(uint64_t* out)
{
    return (int)syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, out, sizeof(*out));
}

/* Allow mask queries. Restrict writes either completely or to calls that
 * also request the old mask, as in a readback-required filter. */
static gboolean restrict_setmask(gboolean require_readback)
{
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_rt_sigprocmask, 0, 11),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SIG_SETMASK, 0, 9),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 5, 0),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, require_readback ? 3 : 2),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, require_readback ? 1 : 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = { .len = sizeof(filter) / sizeof(filter[0]), .filter = filter };
    uint64_t mask, old_mask;
    return read_mask(&mask) == 0 &&
        prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) == 0 &&
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0 &&
        syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &mask, sizeof(mask)) == 0 &&
        syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, sizeof(mask)) == -1 &&
        errno == EPERM &&
        (!require_readback ||
         (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, &old_mask, sizeof(mask)) == 0 &&
          old_mask == mask));
}

void peak_test_fatal_release(const char* reason, PeakDetachStatus status)
{
    if (mode == MASK_DENIED_LATE) {
        if (strcmp(reason, "signal trap application mask restoration") != 0 ||
            status != PEAK_DETACH_STATUS_UNSUPPORTED || atomic_load(&trap_count) != 0 ||
            write(fatal_witness_fd, "M", 1) != 1)
            _exit(99);
    }
}

static void usr1_handler(int sig)
{
    (void)sig;
    atomic_fetch_add_explicit(&usr1_count, 1, memory_order_relaxed);
}

static void trap_handler(int sig, siginfo_t* info, void* context)
{
    int saved = errno;
    (void)sig;
    if (mode == TRAP_ONSTACK) {
        const uintptr_t stack_address = (uintptr_t)&saved;
        trap_used_altstack = stack_address >= (uintptr_t)trap_stack &&
            stack_address < (uintptr_t)trap_stack + sizeof(trap_stack);
    }
    uint64_t mask = 0, interrupted_mask;
    const uint64_t original = atomic_load(&original_mask);
    const uint64_t expected = original | (UINT64_C(1) << (SIGALRM - 1));
    memcpy(&interrupted_mask, &((ucontext_t*)context)->uc_sigmask, sizeof(interrupted_mask));
    atomic_store(&trap_mask_ok,
        read_mask(&mask) == 0 && mask == expected && interrupted_mask == original);
    atomic_store(&trap_code, info->si_code);
    atomic_fetch_add(&trap_count, 1);
    errno = saved;
}

static void* worker(void* unused)
{
    (void)unused;
    if (mode == CANCEL && pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL))
        abort();
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR2);
    if (mode == BLOCKED_TRAP)
        sigaddset(&block, SIGTRAP);
    uint64_t mask;
    if (pthread_sigmask(SIG_BLOCK, &block, NULL) || read_mask(&mask))
        abort();
    if ((mode == MASK_DENIED_LATE || mode == MASK_REQUIRES_READBACK) &&
        !restrict_setmask(mode == MASK_REQUIRES_READBACK))
        abort();
    atomic_store(&original_mask, mask);
    atomic_store_explicit(&tid, (int)syscall(SYS_gettid), memory_order_release);
    peak_mask_spin(&running, &ready);
    if (read_mask(&final_mask))
        abort();
    return NULL;
}

/* Use the kernel's actual per-thread mask and pending bits; checking only
 * a short absence of handler execution would admit a descheduled worker. */
static int status_mask(long worker_tid, const char* field, uint64_t* out)
{
    char path[64], line[256];
    snprintf(path, sizeof(path), "/proc/self/task/%ld/status", worker_tid);
    FILE* file = fopen(path, "r");
    if (file == NULL)
        return -1;
    unsigned long long mask = 0;
    int value = -1;
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, field, strlen(field)) == 0 &&
            sscanf(line + strlen(field), "%llx", &mask) == 1) {
            *out = mask;
            value = 0;
            break;
        }
    }
    fclose(file);
    return value;
}

static int status_bit(long worker_tid, const char* field, int sig)
{
    uint64_t mask;
    if (status_mask(worker_tid, field, &mask) != 0) return -1;
    return (mask & (UINT64_C(1) << (sig - 1))) != 0;
}

void peak_test_after_signal_forward_effect(int action)
{
    if (action != PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE)
        abort();
    effects++;
    if (mode == EVACUATE)
        atomic_store(&running, 0);
}

static gboolean run_parked(const PeakDetachHelperThreadSnapshot* snapshots,
                           uint32_t count, void* data)
{
    (void)data;
    int t = atomic_load(&tid);
    gboolean arrived = FALSE;
    for (uint32_t i = 0; i < count; i++)
        if (snapshots[i].tid == t &&
            snapshots[i].pc >= (uintptr_t)peak_mask_spin_begin &&
            snapshots[i].pc < (uintptr_t)peak_mask_spin_end)
            arrived = TRUE;
    if (!arrived)
        return FALSE;
    if (mode == CANCEL) {
        /* An asynchronous pthread_cancel must remain pending on the parked
         * peer, rather than unwinding across an unacknowledged STOP. Do not
         * depend on libc's private cancellation signal number. */
        uint64_t before, after;
        return status_mask(t, "SigPnd:", &before) == 0 &&
            pthread_cancel(peer) == 0 &&
            status_mask(t, "SigPnd:", &after) == 0 &&
            (after & ~before) != 0;
    }
    /* Send even if the observed mask is wrong, so the baseline regression
     * exercises a real application delivery in the STOP window. */
    int blocked = status_bit(t, "SigBlk:", SIGUSR1);
    if (syscall(SYS_tgkill, getpid(), t, SIGUSR1) != 0 || blocked != 1 ||
        status_bit(t, "SigPnd:", SIGUSR1) != 1 || atomic_load(&usr1_count) != 0)
        return FALSE;
    if (mode == NORMAL || mode == MASK_DENIED_INITIAL ||
        mode == TRAP_ONSTACK || mode == TRAP_RESET || mode == TRAP_IGNORE)
        return TRUE;

    unsigned char before[4];
    memcpy(before, peak_mask_spin_end, sizeof(before));
    if ((mode == FOREIGN_TRAP || mode == MASK_DENIED_LATE ||
         mode == MASK_REQUIRES_READBACK) &&
        (syscall(SYS_tgkill, getpid(), t, SIGTRAP) != 0 ||
         status_bit(t, "SigPnd:", SIGTRAP) != 1))
        return FALSE;
    uintptr_t sampled_pc = 0;
    gboolean published = FALSE;
    gboolean ok = peak_detach_controller_test_signal_effect(t,
        PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE,
        (uintptr_t)peak_mask_spin_begin,
        (size_t)(peak_mask_spin_end - peak_mask_spin_begin),
        &sampled_pc, &published);
    return ok == (mode == EVACUATE) &&
        effects == (mode == BLOCKED_TRAP ? 0 : 1) &&
        memcmp(before, peak_mask_spin_end, sizeof(before)) == 0 &&
        atomic_load(&trap_count) == 0 && atomic_load(&usr1_count) == 0;
}

int main(int argc, char** argv)
{
    if (argc != 2) return EXIT_FAILURE;
    if (strcmp(argv[1], "normal") == 0) mode = NORMAL;
    else if (strcmp(argv[1], "evacuate") == 0) mode = EVACUATE;
    else if (strcmp(argv[1], "foreign-trap") == 0) mode = FOREIGN_TRAP;
    else if (strcmp(argv[1], "blocked-trap") == 0) mode = BLOCKED_TRAP;
    else if (strcmp(argv[1], "cancel") == 0) mode = CANCEL;
    else if (strcmp(argv[1], "mask-denied-initial") == 0) mode = MASK_DENIED_INITIAL;
    else if (strcmp(argv[1], "mask-denied-late") == 0) mode = MASK_DENIED_LATE;
    else if (strcmp(argv[1], "mask-requires-readback") == 0) mode = MASK_REQUIRES_READBACK;
    else if (strcmp(argv[1], "trap-onstack") == 0) mode = TRAP_ONSTACK;
    else if (strcmp(argv[1], "trap-reset") == 0) mode = TRAP_RESET;
    else if (strcmp(argv[1], "trap-ignore") == 0) mode = TRAP_IGNORE;
    else return EXIT_FAILURE;
    if (mode == MASK_DENIED_LATE) {
        int witness[2];
        if (pipe(witness)) return EXIT_FAILURE;
        pid_t child = fork();
        if (child < 0) return EXIT_FAILURE;
        if (child > 0) {
            close(witness[1]);
            int status;
            char marker;
            if (waitpid(child, &status, 0) != child) return EXIT_FAILURE;
            gboolean expected = read(witness[0], &marker, 1) == 1 && marker == 'M';
            close(witness[0]);
            printf("STOP late mask denial: status=%d correct_reason=%d\n", status, expected);
            return expected && WIFEXITED(status) && WEXITSTATUS(status) == 128 ?
                EXIT_SUCCESS : EXIT_FAILURE;
        }
        close(witness[0]);
        fatal_witness_fd = witness[1];
    }
    struct sigaction action = {0};
    sigemptyset(&action.sa_mask);
    action.sa_handler = usr1_handler;
    if (sigaction(SIGUSR1, &action, NULL)) return EXIT_FAILURE;
    action.sa_sigaction = trap_handler;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaddset(&action.sa_mask, SIGALRM);
    if (mode == TRAP_ONSTACK) {
        stack_t stack = { .ss_sp = trap_stack, .ss_size = sizeof(trap_stack) };
        if (sigaltstack(&stack, NULL)) return EXIT_FAILURE;
        action.sa_flags |= SA_ONSTACK;
    } else if (mode == TRAP_RESET) {
        action.sa_flags |= SA_RESETHAND;
    } else if (mode == TRAP_IGNORE) {
        action.sa_handler = SIG_IGN;
        action.sa_flags = 0;
    }
    if (sigaction(SIGTRAP, &action, NULL)) return EXIT_FAILURE;
    peak_detach_controller_configure_mpi_process(FALSE);
    peak_detach_controller_note_thread_creation_gate_installed(TRUE);
    if (mode != MASK_DENIED_INITIAL && mode != MASK_REQUIRES_READBACK &&
        peak_detach_controller_test_signal_backend_signum() <= 0)
        return EXIT_FAILURE;
    if (pthread_create(&peer, NULL, worker, NULL)) return EXIT_FAILURE;
    while (!atomic_load_explicit(&ready, memory_order_acquire))
        sched_yield();
    if (mode == MASK_DENIED_INITIAL || mode == MASK_REQUIRES_READBACK) {
        /* Existing peer: do not create threads under a filter denying libc's
         * own mask restoration. Ordinary STOP must work with both filters.
         * Only the readback filter allows PEAK's optional trap action. */
        struct sigaction actual;
        if (!restrict_setmask(mode == MASK_REQUIRES_READBACK) ||
            peak_detach_controller_test_signal_backend_signum() <= 0 ||
            sigaction(SIGTRAP, NULL, &actual) ||
            (actual.sa_sigaction == trap_handler) != (mode == MASK_DENIED_INITIAL))
            return EXIT_FAILURE;
    }
    /* The assembly publishes readiness from within the known spin range. */
    gboolean ok = peak_detach_controller_test_signal_window(run_parked, NULL);
    atomic_store(&running, 0);
    void* result;
    if (pthread_join(peer, &result)) return EXIT_FAILURE;
    if (mode == CANCEL) {
        printf("STOP cancel: pending=%d canceled=%d\n", ok, result == PTHREAD_CANCELED);
        return ok && result == PTHREAD_CANCELED ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (mode == TRAP_ONSTACK || mode == TRAP_RESET || mode == TRAP_IGNORE) {
        struct sigaction actual;
        if (raise(SIGTRAP) || sigaction(SIGTRAP, NULL, &actual))
            return EXIT_FAILURE;
        gboolean native_delivery;
        if (mode == TRAP_ONSTACK)
            native_delivery = trap_used_altstack && (actual.sa_flags & SA_RESTART) == 0;
        else
            native_delivery = actual.sa_handler == (mode == TRAP_RESET ? SIG_DFL : SIG_IGN);
        printf("STOP %s: parked=%d native_delivery=%d\n", argv[1], ok, native_delivery);
        return ok && native_delivery && atomic_load(&usr1_count) == 1 &&
            atomic_load(&trap_count) == (mode == TRAP_IGNORE ? 0 : 1) ?
            EXIT_SUCCESS : EXIT_FAILURE;
    }
    gboolean foreign = mode == FOREIGN_TRAP || mode == MASK_REQUIRES_READBACK;
    gboolean delivered = atomic_load(&usr1_count) == 1 &&
        atomic_load(&trap_count) == (foreign ? 1 : 0);
    if (foreign)
        delivered = delivered && atomic_load(&trap_code) == SI_TKILL &&
                    atomic_load(&trap_mask_ok);
    printf("STOP %s: parked=%d signal_delivery=%d original_mask=%llx final_mask=%llx effects=%d\n",
        argv[1], ok, delivered, (unsigned long long)atomic_load(&original_mask),
        (unsigned long long)final_mask, effects);
    return ok && delivered && atomic_load(&original_mask) == final_mask ? EXIT_SUCCESS : EXIT_FAILURE;
}
