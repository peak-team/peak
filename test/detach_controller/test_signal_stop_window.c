/* Real receipt-backed STOP, tested independently of Gum entry installation.
 * The only test seam observes a real temporary breakpoint write. */
#define _GNU_SOURCE
#include "detach_controller.h"
#include "detach_helper_protocol.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

extern gboolean peak_detach_controller_test_signal_window(
    gboolean (*body)(const PeakDetachHelperThreadSnapshot*, uint32_t, void*),
    void*);
extern gboolean peak_detach_controller_test_signal_effect(
    long, int, uintptr_t, size_t, uintptr_t*, gboolean*);

static atomic_int tid, ready, running = 1, usr1_count, trap_count, trap_code, trap_mask_ok;
static _Atomic uint64_t original_mask;
static uint64_t final_mask;
static int mode, effects;
static pthread_t peer;
enum { NORMAL, EVACUATE, FOREIGN_TRAP, BLOCKED_TRAP, CANCEL };

extern const unsigned char peak_mask_spin_begin[], peak_mask_spin_end[];
__attribute__((naked, noinline)) static void spin(atomic_int* flag __attribute__((unused)),
                                                atomic_int* entered __attribute__((unused)))
{
#if defined(__x86_64__)
    asm volatile(".global peak_mask_spin_begin\n"
                 "peak_mask_spin_begin: movl $1,(%rsi)\n"
                 "1: cmpl $0,(%rdi)\n"
                 "jne 1b\n"
                 ".global peak_mask_spin_end\n"
                 "peak_mask_spin_end: ret\n");
#elif defined(__aarch64__)
    asm volatile(".global peak_mask_spin_begin\n"
                 "peak_mask_spin_begin: mov w2,#1\n"
                 "stlr w2,[x1]\n"
                 "1: ldar w2,[x0]\n"
                 "cbnz w2,1b\n"
                 ".global peak_mask_spin_end\n"
                 "peak_mask_spin_end: ret\n");
#else
#error unsupported architecture
#endif
}

static int read_mask(uint64_t* out)
{
    return (int)syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, out, sizeof(*out));
}

static void usr1_handler(int sig)
{
    (void)sig;
    atomic_fetch_add_explicit(&usr1_count, 1, memory_order_relaxed);
}

static void trap_handler(int sig, siginfo_t* info, void* context)
{
    int saved = errno;
    (void)sig; (void)context;
    uint64_t mask = 0;
    uint64_t expected = atomic_load(&original_mask) | (UINT64_C(1) << (SIGUSR2 - 1));
    atomic_store(&trap_mask_ok, read_mask(&mask) == 0 && mask == expected);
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
    atomic_store(&original_mask, mask);
    atomic_store_explicit(&tid, (int)syscall(SYS_gettid), memory_order_release);
    spin(&running, &ready);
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
    if (mode == NORMAL)
        return TRUE;

    unsigned char before[4];
    memcpy(before, peak_mask_spin_end, sizeof(before));
    if (mode == FOREIGN_TRAP &&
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
    else return EXIT_FAILURE;
    struct sigaction action = {0};
    sigemptyset(&action.sa_mask);
    action.sa_handler = usr1_handler;
    if (sigaction(SIGUSR1, &action, NULL)) return EXIT_FAILURE;
    action.sa_sigaction = trap_handler;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaddset(&action.sa_mask, SIGUSR2);
    if (sigaction(SIGTRAP, &action, NULL)) return EXIT_FAILURE;
    peak_detach_controller_configure_mpi_process(FALSE);
    peak_detach_controller_note_thread_creation_gate_installed(TRUE);
    if (peak_detach_controller_test_signal_backend_signum() <= 0)
        return EXIT_FAILURE;
    if (pthread_create(&peer, NULL, worker, NULL)) return EXIT_FAILURE;
    while (!atomic_load_explicit(&ready, memory_order_acquire))
        sched_yield();
    /* The assembly publishes readiness from within the known spin range. */
    gboolean ok = peak_detach_controller_test_signal_window(run_parked, NULL);
    atomic_store(&running, 0);
    void* result;
    if (pthread_join(peer, &result)) return EXIT_FAILURE;
    if (mode == CANCEL) {
        printf("STOP cancel: pending=%d canceled=%d\n", ok, result == PTHREAD_CANCELED);
        return ok && result == PTHREAD_CANCELED ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    gboolean delivered = atomic_load(&usr1_count) == 1 &&
        atomic_load(&trap_count) == (mode == FOREIGN_TRAP ? 1 : 0);
    if (mode == FOREIGN_TRAP)
        delivered = delivered && atomic_load(&trap_code) == SI_TKILL &&
                    atomic_load(&trap_mask_ok);
    printf("STOP %s: parked=%d signal_delivery=%d original_mask=%llx final_mask=%llx effects=%d\n",
        argv[1], ok, delivered, (unsigned long long)atomic_load(&original_mask),
        (unsigned long long)final_mask, effects);
    return ok && delivered && atomic_load(&original_mask) == final_mask ? EXIT_SUCCESS : EXIT_FAILURE;
}
