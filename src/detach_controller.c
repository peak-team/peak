#define _GNU_SOURCE
#include "internal/filesystem_stat_guard.h"
#include "detach_controller.h"
#include "detach_helper_protocol.h"
#include "internal/exec_raw_syscall.h"
#include "logging.h"
#include "internal/signal_policy_internal.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#ifdef PEAK_ATTACH_RUNTIME
#include <spawn.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/futex.h>
#endif

#define PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS 10000
#define PEAK_DETACH_MAX_PHYSICAL_PATCH_RECORDS 8192u
#define PEAK_DETACH_HELPER_PROTOCOL_FD 3
#define PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS \
    PEAK_DETACH_HELPER_MAX_BATCH_WRITES
#define PEAK_STRICT_GATE_WAIT_TIMEOUT_MS_ENV "PEAK_STRICT_GATE_WAIT_TIMEOUT_MS"
#define PEAK_STRICT_GATE_WAIT_DEFAULT_TIMEOUT_MS 10000u
#define PEAK_DETACH_ACCOUNTING_SNAPSHOT_MAX_ATTEMPTS 64u

#undef g_printerr
#define g_printerr(...) peak_log_warn(__VA_ARGS__)

typedef enum {
    PEAK_SAFE_DETACH_MODE_COMPATIBILITY = 0,
    PEAK_SAFE_DETACH_MODE_STRICT
} PeakSafeDetachMode;

static _Atomic unsigned long long
    peak_detach_accounting_completed_stop_window_count = 0;
static _Atomic unsigned long long
    peak_detach_accounting_failed_stop_window_count = 0;
static _Atomic unsigned long long
    peak_detach_accounting_stop_window_wall_ns = 0;
static _Atomic unsigned long long peak_detach_accounting_sequence = 0;
static _Atomic int peak_detach_mpi_process = 0;
#ifdef PEAK_ATTACH_RUNTIME
static __thread gboolean peak_pthread_bootstrap_active;
#endif

static unsigned long long
peak_detach_controller_seconds_to_ns(double seconds)
{
    if (seconds <= 0.0) {
        return 0;
    }
    if (seconds >= (double)ULLONG_MAX / 1e9) {
        return ULLONG_MAX;
    }
    return (unsigned long long)(seconds * 1e9 + 0.5);
}

#ifndef PEAK_HAVE_GUM_PEAK_PC_API
static gboolean warned_missing_gum_api = FALSE;
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <ucontext.h>

typedef enum {
    PEAK_DETACH_REQUESTED_BACKEND_AUTO = 0,
    PEAK_DETACH_REQUESTED_BACKEND_HELPER,
    PEAK_DETACH_REQUESTED_BACKEND_SIGNAL
} PeakDetachRequestedBackend;

static gboolean peak_detach_controller_signal_backend_supported(void);

static pthread_once_t backend_configuration_initialized = PTHREAD_ONCE_INIT;
static PeakDetachRequestedBackend configured_requested_backend =
    PEAK_DETACH_REQUESTED_BACKEND_AUTO;
static gboolean configured_auto_signal_only = FALSE;
static gboolean configured_auto_ptrace_requires_signal = FALSE;
static long configured_auto_ptrace_scope = -1;

typedef enum {
    PEAK_DETACH_HOLD_BACKEND_NONE = 0,
    PEAK_DETACH_HOLD_BACKEND_HELPER,
    PEAK_DETACH_HOLD_BACKEND_SIGNAL
} PeakDetachHoldBackend;

typedef struct {
    gboolean active;
    gboolean uses_physical_patch;
    gboolean mutates_entry_bytes;
    gboolean mutates_gum_metadata;
    gboolean frees_listener_state;
    gboolean requires_target_entry_idle;
    PeakDetachOperation operation;
    PeakDetachHoldBackend backend;
    PeakDetachHelperInstruction instructions[PEAK_DETACH_HELPER_MAX_INSTRUCTIONS];
    uint32_t instruction_count;
    void* batch_workspace;
    void* patch_snapshot;
} PeakDetachHeldMutation;

typedef struct {
    gboolean used;
    size_t hook_id;
    gpointer function_address;
    uint8_t active_patch[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];
    uint32_t patch_size;
} PeakDetachPhysicalPatchRecord;

typedef struct {
    gboolean has_context;
    gboolean has_patch;
    GumPeakPcDiagnostics diagnostics;
    uint8_t active_patch[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];
    uint8_t original_prologue[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];
    guint prologue_len;
} PeakDetachGumSnapshot;

typedef struct {
    gboolean valid;
    gboolean safe;
    gboolean uses_physical_patch;
    PeakDetachGumSnapshot snapshot;
} PeakDetachBatchCandidate;

typedef struct {
    /* Each candidate is copied into the aggregate before this is reused. */
    PeakDetachHeldMutation scratch;
    PeakDetachBatchCandidate candidates[];
} PeakDetachBatchWorkspace;

#define PEAK_SIGNAL_SLOT_OPEN UINT64_C(1)
#define PEAK_SIGNAL_SLOT_READER UINT64_C(2)
#define PEAK_SIGNAL_SLOT_READERS UINT64_C(65534)

typedef struct {
    _Atomic uint64_t lifetime;
    _Atomic int active_epoch;
    _Atomic int arrived_epoch;
    _Atomic int done_epoch;
    _Atomic int rewrite_epoch;
    _Atomic int rewrite_status;
    _Atomic int evacuate_epoch;
    _Atomic int evacuate_started_epoch;
    /* Only the stopped thread writes/consumes this original kernel mask across
     * the STOP sigreturn and temporary-breakpoint delivery. */
    uint64_t pre_evacuation_mask;
    _Atomic int evacuation_trap_blocked;
    _Atomic int evacuated_epoch;
    _Atomic int evacuate_status;
    _Atomic int tid;
    _Atomic(uintptr_t) pc;
    _Atomic(uintptr_t) new_pc;
    _Atomic(uintptr_t) evacuate_breakpoint_pc;
} PeakDetachSignalSlot;

typedef struct {
    _Atomic int tid;
    _Atomic int gate_epoch;
} PeakDetachGateWaiterSlot;

#define PEAK_SIGNAL_RECEIPT_PUBLISHED UINT64_C(1)
#define PEAK_SIGNAL_RECEIPT_SENT UINT64_C(2)
#define PEAK_SIGNAL_RECEIPT_SEEN UINT64_C(4)
#define PEAK_SIGNAL_RECEIPT_RETIRED UINT64_C(8)
#define PEAK_SIGNAL_RECEIPT_FLAGS UINT64_C(15)

typedef struct {
    _Atomic uint64_t state;
    _Atomic int epoch;
    _Atomic int tid;
    _Atomic int signum;
} PeakDetachSignalReceipt;

typedef struct {
    uint32_t index;
    uint64_t tag;
} PeakDetachSignalReceiptReference;


static gboolean peak_detach_controller_wait_fd(int fd, short events,
                                               int64_t deadline);
static void peak_detach_controller_signal_release_or_fatal(const char* context);
static void peak_detach_controller_signal_receipts_after_fork_child(void);
static void peak_detach_controller_signal_slots_after_fork_child(void);
static void peak_detach_controller_signal_wake_release_waiters(void);
static void peak_detach_controller_signal_handler(int signo,
                                                  siginfo_t* info,
                                                  void* context);
static void peak_detach_controller_signal_trap_handler(int signo,
                                                       siginfo_t* info,
                                                       void* context);
static void peak_detach_controller_init_signal_backend_once(void);
static void peak_detach_controller_cache_helper_configuration(void);
static int peak_detach_controller_signal_tid_blocks_reserved_once(pid_t tid);
static PeakDetachStatus peak_detach_controller_errno_status(void);
static double peak_detach_controller_monotonic_second(void);
extern char** environ;

static pthread_mutex_t mutation_guard_mutex;
static pthread_once_t mutation_guard_mutex_initialized = PTHREAD_ONCE_INIT;
static pthread_once_t atfork_initialized = PTHREAD_ONCE_INIT;
static int helper_fd = -1;
static pid_t helper_pid = -1;
static pid_t helper_owner_pid = -1;
static gboolean helper_warmup_active = FALSE;
static gboolean helper_warmup_failed = FALSE;
static PeakDetachStatus helper_warmup_status = PEAK_DETACH_STATUS_SAFE;
static gboolean warned_helper_unavailable = FALSE;
static gboolean warned_auto_helper_ptrace_scope = FALSE;
static gboolean warned_auto_mpi_signal_backend = FALSE;
static gboolean warned_signal_gate_unavailable = FALSE;
static gboolean warned_helper_gate_unavailable = FALSE;
static gboolean warned_strict_gate_wait_timeout = FALSE;
static gboolean signal_breakpoint_supported = FALSE;
static struct sigaction previous_trap_action;
static char resolved_helper_path[PATH_MAX];
static char** configured_helper_env = NULL;
static pthread_once_t helper_configuration_initialized = PTHREAD_ONCE_INIT;
#if defined(PEAK_ATTACH_RUNTIME) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
typedef struct {
    GumPeakStagedMutation* stage;
    GumInterceptor* interceptor;
    gpointer address;
    gpointer canonical;
    gpointer* original_output;
    guint8 active[32], original[32];
    guint size;
} PeakAttachStage;
static PeakAttachStage attach_stages[PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS];
static size_t attach_stage_count;

static void
peak_attach_finish_stages(gboolean committed)
{
    while (attach_stage_count != 0) {
        PeakAttachStage* stage = &attach_stages[--attach_stage_count];
        gum_interceptor_peak_finish_staged_mutation(stage->stage, committed);
        if (!committed && stage->original_output != NULL)
            *stage->original_output = NULL;
        memset(stage, 0, sizeof(*stage));
    }
}

static gboolean
peak_attach_prepare_stages(const PeakDetachRequest* requests, size_t count)
{
    if (count > PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS || attach_stage_count != 0)
        return FALSE;
    for (size_t i = 0; i < count; i++) {
        const PeakDetachRequest* request = &requests[i];
        if (request->operation != PEAK_DETACH_OPERATION_ATTACH &&
            request->operation != PEAK_DETACH_OPERATION_REPLACE)
            continue;
        PeakAttachStage* stage = &attach_stages[attach_stage_count];
        if (!gum_interceptor_peak_prepare_staged_mutation(request->interceptor,
                request->function_address, request->listener, request->attach_options,
                request->replacement_function, request->original_function,
                &stage->stage)) {
            peak_attach_finish_stages(FALSE);
            return FALSE;
        }
        attach_stage_count++;
        stage->interceptor = request->interceptor;
        stage->address = request->function_address;
        stage->original_output = request->original_function;
        if (!gum_interceptor_peak_staged_mutation_patch(stage->stage,
                &stage->canonical, stage->active, stage->original, &stage->size) ||
            stage->size == 0 || stage->size > sizeof(stage->active)) {
            peak_attach_finish_stages(FALSE);
            return FALSE;
        }
    }
    return TRUE;
}
#endif

static PeakDetachHeldMutation held_mutation = { 0 };

static void
peak_detach_controller_clear_held_mutation(void)
{
    /* Instructions beyond instruction_count are unused. */
    held_mutation.active = FALSE;
    held_mutation.uses_physical_patch = FALSE;
    held_mutation.mutates_entry_bytes = FALSE;
    held_mutation.mutates_gum_metadata = FALSE;
    held_mutation.frees_listener_state = FALSE;
    held_mutation.requires_target_entry_idle = FALSE;
    held_mutation.operation = PEAK_DETACH_OPERATION_ATTACH;
    held_mutation.backend = PEAK_DETACH_HOLD_BACKEND_NONE;
    held_mutation.instruction_count = 0;
}

static void
peak_detach_controller_dispose_held_buffers(void)
{
    if (held_mutation.batch_workspace != NULL) {
        free(held_mutation.patch_snapshot);
        free(held_mutation.batch_workspace);
        held_mutation.patch_snapshot = held_mutation.batch_workspace = NULL;
    }
}

static PeakDetachPhysicalPatchRecord physical_patch_records[PEAK_DETACH_MAX_PHYSICAL_PATCH_RECORDS];
/* Coordinator-only, protected by the mutation guard. */
static gboolean signal_forward_effect_started;
static gboolean
peak_detach_controller_signal_check_contamination(PeakDetachStatus *status_out);

static gboolean peak_detach_controller_evacuate_backend(
    PeakDetachHoldBackend backend, uint32_t instruction_count,
    PeakDetachHelperInstruction *instructions, PeakDetachStatus *status_out);

static double held_mutation_started_at = 0.0;
static double last_stop_window_us = 0.0;
static _Atomic int trace_diagnostics_enabled = 0;
static pthread_once_t signal_backend_initialized = PTHREAD_ONCE_INIT;
static _Atomic int signal_backend_signum = 0;
static int signal_trap_handler_installed = 0;
static _Atomic int signal_epoch_counter = 1;
static _Atomic int signal_hold_epoch = 0;
static _Atomic int signal_release_epoch = 0;
static _Atomic int signal_wait_sequence = 0;
#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int signal_test_wait_count = 0;
#endif
static _Atomic int strict_mutation_thread_gate = 0;
static _Atomic int strict_mutation_thread_gate_epoch = 1;
static _Atomic int strict_mutation_thread_gate_installed = 0;
#ifdef PEAK_ENABLE_TEST_HOOKS
static useconds_t configured_test_gate_delay_us = 0;
#endif
static PeakDetachSignalSlot signal_slots[PEAK_DETACH_HELPER_MAX_THREADS];
static _Atomic uint32_t current_slot_indices[PEAK_DETACH_HELPER_MAX_THREADS];
/* Controller-only, nonwrapping physical-slot allocation identity. */
static uint64_t signal_slot_next_ticket = 1;
static pid_t atfork_calling_tid;
static PeakDetachSignalReceipt signal_receipts[PEAK_DETACH_HELPER_MAX_THREADS];
/* Controller-owned, nonwrapping allocation tickets distinguish every reuse. */
static uint64_t signal_receipt_next_ticket = 1;
/* Controller-only, protected by the mutation guard. Every publication raises
 * this bound as needed; clearing or reclaiming a record never lowers it.
 * Handlers do not read it and retain the full fixed-pool lookup. */
static uint32_t signal_receipt_high_water = 0;
/* Controller-only mapping, protected by the existing mutation guard. */
static PeakDetachSignalReceiptReference
    signal_initial_receipts[PEAK_DETACH_HELPER_MAX_THREADS];
static PeakDetachGateWaiterSlot gate_waiter_slots[PEAK_DETACH_HELPER_MAX_THREADS];
static _Atomic uint32_t signal_slot_count = 0;
static pthread_once_t strict_gate_wait_timeout_initialized =
    PTHREAD_ONCE_INIT;
static double strict_gate_wait_timeout_s =
    (double)PEAK_STRICT_GATE_WAIT_DEFAULT_TIMEOUT_MS / 1000.0;

#if defined(__linux__)
/*
 * This same-address futex access is an explicit supported Linux compiler ABI
 * contract for _Atomic int, not a universal C11 representation proof.
 */
_Static_assert(sizeof(signal_wait_sequence) == sizeof(int),
               "futex wait word must match int storage");
_Static_assert(sizeof(int) * CHAR_BIT == 32,
               "Linux futex wait word must be exactly 32 bits");
_Static_assert(_Alignof(_Atomic int) == _Alignof(int),
               "futex wait word must retain int alignment");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
               "Linux futex wait word must be always lock-free");

static int*
peak_detach_controller_signal_wait_futex_word(void)
{
    return (int*)(void*)&signal_wait_sequence;
}
#endif

static void
peak_detach_controller_raw_close(int fd)
{
    if (fd >= 0) {
        (void)syscall(SYS_close, fd);
    }
}

static int
peak_detach_controller_signal_backend_signum_load(void)
{
    return atomic_load_explicit(&signal_backend_signum, memory_order_acquire);
}

static void
peak_detach_controller_signal_backend_signum_store(int signum)
{
    atomic_store_explicit(&signal_backend_signum, signum, memory_order_release);
}

static unsigned int
peak_detach_controller_parse_uint_env(const char* name,
                                      unsigned int default_value)
{
    const char* value = g_getenv(name);
    char* end = NULL;
    unsigned long parsed;

    if (value == NULL || value[0] == '\0') {
        return default_value;
    }

    errno = 0;
    parsed = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed > G_MAXUINT) {
        peak_log_info("[peak] ignoring invalid %s=%s\n", name, value);
        return default_value;
    }

    return (unsigned int)parsed;
}

static void
peak_detach_controller_init_strict_gate_wait_timeout_once(void)
{
    unsigned int timeout_ms =
        peak_detach_controller_parse_uint_env(
            PEAK_STRICT_GATE_WAIT_TIMEOUT_MS_ENV,
            PEAK_STRICT_GATE_WAIT_DEFAULT_TIMEOUT_MS);

    strict_gate_wait_timeout_s =
        timeout_ms == 0 ? 0.0 : (double)timeout_ms / 1000.0;
}

static void
peak_detach_controller_init_strict_gate_wait_timeout(void)
{
    (void)pthread_once(&strict_gate_wait_timeout_initialized,
                       peak_detach_controller_init_strict_gate_wait_timeout_once);
}
#endif

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
static gboolean
peak_detach_controller_write_ranges_overlap(
    const PeakDetachHelperInstruction* left,
    const PeakDetachHelperInstruction* right)
{
    uint64_t left_start = left->address;
    uint64_t right_start = right->address;
    uint64_t left_end = left_start + left->size;
    uint64_t right_end = right_start + right->size;

    if (left_end < left_start || right_end < right_start) {
        return TRUE;
    }

    return left_start < right_end && right_start < left_end;
}

static void
peak_detach_controller_init_mutation_guard(void)
{
    pthread_mutexattr_t attr;

    if (pthread_mutexattr_init(&attr) != 0) {
        _exit(128);
    }
    if (pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) != 0 ||
        pthread_mutex_init(&mutation_guard_mutex, &attr) != 0) {
        pthread_mutexattr_destroy(&attr);
        _exit(128);
    }
    pthread_mutexattr_destroy(&attr);
}

static void
peak_detach_controller_lock_mutation_guard(void)
{
    (void)pthread_once(&mutation_guard_mutex_initialized,
                       peak_detach_controller_init_mutation_guard);
    (void)pthread_mutex_lock(&mutation_guard_mutex);
    peak_signal_policy_push_migration_disabled();
    peak_filesystem_stat_guard_controller_enter();
}

static void
peak_detach_controller_unlock_mutation_guard(void)
{
    peak_filesystem_stat_guard_controller_leave();
    peak_signal_policy_pop_migration_disabled();
    (void)pthread_mutex_unlock(&mutation_guard_mutex);
}

static void
peak_detach_controller_begin_thread_creation_gate(void)
{
    int epoch = atomic_fetch_add_explicit(&strict_mutation_thread_gate_epoch,
                                          1,
                                          memory_order_acq_rel) + 1;
    if (epoch <= 0) {
        epoch = 1;
        atomic_store_explicit(&strict_mutation_thread_gate_epoch,
                              1,
                              memory_order_release);
    }
    atomic_store_explicit(&strict_mutation_thread_gate, epoch, memory_order_release);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
static void
peak_detach_controller_test_delay_after_gate_begin(void)
{
    if (configured_test_gate_delay_us != 0) {
        usleep(configured_test_gate_delay_us);
    }
}
#else
static void
peak_detach_controller_test_delay_after_gate_begin(void)
{
}
#endif

static void
peak_detach_controller_end_thread_creation_gate(void)
{
    atomic_store_explicit(&strict_mutation_thread_gate, 0, memory_order_release);
}

static void
peak_detach_controller_publish_gate_waiter(pid_t tid, int gate_epoch)
{
    if (tid <= 0 || gate_epoch <= 0) {
        return;
    }

    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        PeakDetachGateWaiterSlot* slot = &gate_waiter_slots[i];
        int slot_tid = atomic_load_explicit(&slot->tid, memory_order_acquire);
        if (slot_tid == (int)tid) {
            atomic_store_explicit(&slot->gate_epoch,
                                  gate_epoch,
                                  memory_order_release);
            return;
        }
        if (slot_tid == 0) {
            int expected = 0;
            if (atomic_compare_exchange_strong_explicit(&slot->tid,
                                                        &expected,
                                                        (int)tid,
                                                        memory_order_acq_rel,
                                                        memory_order_acquire)) {
                atomic_store_explicit(&slot->gate_epoch,
                                      gate_epoch,
                                      memory_order_release);
                return;
            }
        }
    }
}

static void
peak_detach_controller_clear_gate_waiter(pid_t tid, int gate_epoch)
{
    if (tid <= 0 || gate_epoch <= 0) {
        return;
    }

    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        PeakDetachGateWaiterSlot* slot = &gate_waiter_slots[i];
        if (atomic_load_explicit(&slot->gate_epoch, memory_order_acquire) == gate_epoch &&
            atomic_load_explicit(&slot->tid, memory_order_acquire) == (int)tid) {
            atomic_store_explicit(&slot->gate_epoch, 0, memory_order_release);
            atomic_store_explicit(&slot->tid, 0, memory_order_release);
            return;
        }
    }
}

static gboolean
peak_detach_controller_thread_is_gate_waiter(pid_t tid, int gate_epoch)
{
    if (tid <= 0 || gate_epoch <= 0) {
        return FALSE;
    }

    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        PeakDetachGateWaiterSlot* slot = &gate_waiter_slots[i];
        if (atomic_load_explicit(&slot->gate_epoch, memory_order_acquire) == gate_epoch &&
            atomic_load_explicit(&slot->tid, memory_order_acquire) == (int)tid) {
            return TRUE;
        }
    }
    return FALSE;
}

void
peak_detach_controller_note_thread_creation_gate_installed(gboolean installed)
{
    atomic_store_explicit(&strict_mutation_thread_gate_installed,
                          installed ? 1 : 0,
                          memory_order_release);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
int
peak_detach_controller_test_thread_creation_gate_epoch(void)
{
    return atomic_load_explicit(&strict_mutation_thread_gate,
                                memory_order_acquire);
}

size_t
peak_detach_controller_test_gate_waiter_count(void)
{
    size_t count = 0;

    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        PeakDetachGateWaiterSlot* slot = &gate_waiter_slots[i];
        if (atomic_load_explicit(&slot->tid, memory_order_acquire) != 0 &&
            atomic_load_explicit(&slot->gate_epoch, memory_order_acquire) != 0) {
            count++;
        }
    }
    return count;
}

gboolean
peak_detach_controller_test_signal_peers_can_be_parked(void)
{
    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    return epoch != 0 &&
           atomic_load_explicit(&signal_release_epoch, memory_order_acquire) != epoch;
}

int
peak_detach_controller_test_signal_backend_signum(void)
{
    (void)pthread_once(&signal_backend_initialized,
                       peak_detach_controller_init_signal_backend_once);
    int reserved = peak_signal_policy_reserved_signal();
    return reserved > 0 ? reserved :
           peak_detach_controller_signal_backend_signum_load();
}
#endif

static gboolean
peak_detach_controller_thread_creation_gate_installed(void)
{
    return atomic_load_explicit(&strict_mutation_thread_gate_installed,
                                memory_order_acquire) != 0;
}

static void
peak_detach_controller_atfork_prepare(void)
{
    peak_detach_controller_lock_mutation_guard();
    peak_signal_policy_controller_prepare_fork();
    atfork_calling_tid = (pid_t)peak_exec_raw_syscall6(SYS_gettid, 0, 0, 0, 0, 0, 0);
}

static void
peak_detach_controller_atfork_parent(void)
{
    peak_signal_policy_controller_after_fork_parent();
    peak_detach_controller_unlock_mutation_guard();
}

static void
peak_detach_controller_atfork_child(void)
{
    if (helper_fd >= 0) {
        peak_detach_controller_raw_close(helper_fd);
    }
    helper_fd = -1;
    helper_pid = -1;
    helper_owner_pid = -1;
    peak_detach_controller_clear_held_mutation();
    /* The child abandons the parent's mutation transaction. Receipt and tagged
     * frame cleanup below still preserve the surviving caller's reader debt. */
    signal_forward_effect_started = FALSE;
    /* The child inherits the actual entry bytes and their restoration
     * recipes together. Only process-specific stop costs start anew. */
    last_stop_window_us = 0.0;
    atomic_store_explicit(&peak_detach_accounting_sequence, 0, memory_order_relaxed);
    atomic_store_explicit(&peak_detach_accounting_completed_stop_window_count, 0, memory_order_relaxed);
    atomic_store_explicit(&peak_detach_accounting_failed_stop_window_count, 0, memory_order_relaxed);
    atomic_store_explicit(&peak_detach_accounting_stop_window_wall_ns, 0, memory_order_relaxed);
    /* Keep AUTO's MPI signal policy for descendants that clear MPI identity. */
    if (configured_requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
        atomic_load_explicit(&peak_detach_mpi_process, memory_order_acquire) != 0) {
        configured_auto_signal_only = TRUE;
    }
    atomic_store_explicit(&peak_detach_mpi_process, 0, memory_order_relaxed);
    peak_detach_controller_signal_receipts_after_fork_child();
    peak_detach_controller_signal_slots_after_fork_child();
    peak_detach_controller_init_mutation_guard();
    /* The parent mutation transaction and fork guard both end in the child. */
    peak_signal_policy_controller_after_fork_child();
    peak_filesystem_stat_guard_controller_after_fork_child();
}

static void
peak_detach_controller_register_atfork(void)
{
#if defined(__GLIBC__) && !defined(PEAK_ATTACH_RUNTIME)
    /* Preload orders the listener lock before this mutation guard. */
    extern void peak_register_controller_fork(void (*)(void), void (*)(void), void (*)(void))
        __attribute__((weak, visibility("hidden")));
    if (peak_register_controller_fork != NULL) {
        peak_register_controller_fork(peak_detach_controller_atfork_prepare,
                                      peak_detach_controller_atfork_parent,
                                      peak_detach_controller_atfork_child);
        return;
    }
#endif
    (void)pthread_atfork(peak_detach_controller_atfork_prepare,
                         peak_detach_controller_atfork_parent,
                         peak_detach_controller_atfork_child);
}

static void
peak_detach_controller_init_atfork_once(void)
{
    (void)pthread_once(&atfork_initialized,
                       peak_detach_controller_register_atfork);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
void
peak_detach_controller_test_register_atfork(void)
{
    peak_detach_controller_init_atfork_once();
}
#endif

static void
peak_detach_controller_reset_inherited_helper_if_needed(void)
{
    pid_t current_pid = getpid();

    if (helper_owner_pid > 0 && helper_owner_pid != current_pid) {
        if (helper_fd >= 0) {
            peak_detach_controller_raw_close(helper_fd);
        }
        helper_fd = -1;
        helper_pid = -1;
        helper_owner_pid = -1;
        peak_detach_controller_clear_held_mutation();
        memset(physical_patch_records, 0, sizeof(physical_patch_records));
    }
}
#endif

static PeakSafeDetachMode
peak_detach_controller_mode(void)
{
    /*
     * Compatibility mode is no longer selectable. Keep this helper as the
     * single policy query used by callers, without rereading configuration in
     * controller mutation paths.
     */
    return PEAK_SAFE_DETACH_MODE_STRICT;
}

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
static void
peak_detach_controller_init_backend_configuration_once(void)
{
    const char* backend_env = g_getenv("PEAK_DETACH_BACKEND");
    const char* mode_env = g_getenv("PEAK_SAFE_DETACH_MODE");
    const char* value =
        backend_env != NULL && backend_env[0] != '\0' ?
            backend_env : mode_env;
    PeakDetachRequestedBackend requested_backend =
        PEAK_DETACH_REQUESTED_BACKEND_AUTO;
    gboolean ptrace_requires_signal = FALSE;
    long ptrace_scope = -1;
#ifdef PEAK_ENABLE_TEST_HOOKS
    const char* test_delay_enabled =
        g_getenv("PEAK_TEST_ENABLE_STRICT_GATE_DELAY");
    const char* test_delay_value =
        g_getenv("PEAK_TEST_STRICT_GATE_DELAY_US");
    if (test_delay_enabled != NULL &&
        (strcmp(test_delay_enabled, "1") == 0 ||
         g_ascii_strcasecmp(test_delay_enabled, "true") == 0 ||
         g_ascii_strcasecmp(test_delay_enabled, "yes") == 0 ||
         g_ascii_strcasecmp(test_delay_enabled, "on") == 0) &&
        test_delay_value != NULL && test_delay_value[0] != '\0') {
        char* end = NULL;

        errno = 0;
        unsigned long parsed_delay = strtoul(test_delay_value, &end, 10);
        if (errno == 0 && end != test_delay_value && *end == '\0' &&
            parsed_delay != 0) {
            if (parsed_delay > 1000000UL) {
                parsed_delay = 1000000UL;
            }
            configured_test_gate_delay_us = (useconds_t)parsed_delay;
        }
    }
#endif

    if (value != NULL) {
        if (g_ascii_strcasecmp(value, "signal") == 0 ||
            g_ascii_strcasecmp(value, "signals") == 0 ||
            g_ascii_strcasecmp(value, "in-process") == 0) {
            requested_backend = PEAK_DETACH_REQUESTED_BACKEND_SIGNAL;
        } else if (g_ascii_strcasecmp(value, "helper") == 0 ||
                   g_ascii_strcasecmp(value, "debugger") == 0 ||
                   g_ascii_strcasecmp(value, "ptrace") == 0) {
            requested_backend = PEAK_DETACH_REQUESTED_BACKEND_HELPER;
        }
    }

#if !defined(PEAK_ATTACH_RUNTIME) && defined(__linux__) && \
    (defined(__x86_64__) || defined(__amd64__) || defined(__aarch64__))
    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO) {
        const char* helper_path = g_getenv("PEAK_DETACH_HELPER");

        /* A persistent helper would keep the application's wait-all loop open. */
        if (helper_path == NULL || helper_path[0] == '\0') {
            configured_auto_signal_only = TRUE;
        }
    }
#endif

#ifdef __linux__
    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO) {
        const char* override = g_getenv("PEAK_TEST_PTRACE_SCOPE");
        char buffer[32];
        const char* scope_value = override;

        if (scope_value == NULL || scope_value[0] == '\0') {
            FILE* fp =
                fopen("/proc/sys/kernel/yama/ptrace_scope", "r");

            if (fp != NULL) {
                if (fgets(buffer, sizeof(buffer), fp) != NULL) {
                    scope_value = buffer;
                }
                fclose(fp);
            }
        }

        if (scope_value != NULL && scope_value[0] != '\0') {
            char* end = NULL;

            errno = 0;
            long parsed_scope = strtol(scope_value, &end, 10);
            if (errno == 0 && end != scope_value) {
                ptrace_scope = parsed_scope;
                ptrace_requires_signal = parsed_scope >= 2;
            }
        }
    }
#endif

#ifdef PEAK_ATTACH_RUNTIME
    /* A dlopen-loaded runtime cannot interpose the application's already-bound
     * signal APIs. Never reserve a signal or fall back to that backend. */
    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_SIGNAL) {
        peak_log_warn("[peak] attach runtime requires the ptrace detach helper; PEAK_DETACH_BACKEND=signal cannot protect an already-running process\n");
    }
    requested_backend = PEAK_DETACH_REQUESTED_BACKEND_HELPER;
    ptrace_requires_signal = FALSE;
#endif
    configured_requested_backend = requested_backend;
    configured_auto_ptrace_requires_signal = ptrace_requires_signal;
    configured_auto_ptrace_scope = ptrace_scope;
}

static void
peak_detach_controller_cache_backend_configuration(void)
{
    (void)pthread_once(&backend_configuration_initialized,
                       peak_detach_controller_init_backend_configuration_once);
}

static PeakDetachRequestedBackend
peak_detach_controller_requested_backend(void)
{
    return configured_requested_backend;
}

static gboolean
peak_detach_controller_auto_should_use_signal_backend(void)
{
    if (atomic_load_explicit(&peak_detach_mpi_process,
                             memory_order_acquire) != 0) {
        if (!warned_auto_mpi_signal_backend) {
            warned_auto_mpi_signal_backend = TRUE;
            peak_log_info("[peak] auto safe detach using signal backend because MPI runtime is present\n");
        }
        return TRUE;
    }

    if (configured_auto_ptrace_requires_signal) {
        if (!warned_auto_helper_ptrace_scope) {
            warned_auto_helper_ptrace_scope = TRUE;
            peak_log_info("[peak] auto safe detach using signal backend because ptrace_scope=%ld blocks helper attachment\n",
                          configured_auto_ptrace_scope);
        }
        return TRUE;
    }

    /* An implicit helper would change the application's waitpid(-1) behavior,
     * even if the signal backend could not initialize. The caller checks
     * signal availability before opening a stop window. */
    return configured_auto_signal_only;
}

static gboolean
peak_detach_controller_status_allows_auto_signal_fallback(PeakDetachStatus status)
{
    return status == PEAK_DETACH_STATUS_PERMISSION_DENIED ||
           status == PEAK_DETACH_STATUS_TIMEOUT ||
           status == PEAK_DETACH_STATUS_UNSUPPORTED;
}
#endif

void
peak_detach_controller_configure_mpi_process(gboolean is_mpi_process)
{
    peak_log_configure();
    peak_signal_policy_configure();
    atomic_store_explicit(&peak_detach_mpi_process,
                          is_mpi_process ? 1 : 0,
                          memory_order_release);
#ifdef PEAK_HAVE_GUM_PEAK_PC_API
#if defined(__GLIBC__) && !defined(PEAK_ATTACH_RUNTIME)
    /* Preload children need a clean reservation even if no mutation has
     * happened yet or MPI activation is deferred. */
    peak_detach_controller_init_atfork_once();
#endif
    peak_detach_controller_init_strict_gate_wait_timeout();
    peak_detach_controller_cache_backend_configuration();
    peak_detach_controller_cache_helper_configuration();
#endif
}

const char*
peak_detach_controller_operation_string(PeakDetachOperation operation)
{
    switch (operation) {
        case PEAK_DETACH_OPERATION_ATTACH:
            return "attach";
        case PEAK_DETACH_OPERATION_DETACH:
            return "detach";
        case PEAK_DETACH_OPERATION_REATTACH:
            return "reattach";
        case PEAK_DETACH_OPERATION_SHUTDOWN:
            return "shutdown";
        case PEAK_DETACH_OPERATION_REPLACE:
            return "replace";
        case PEAK_DETACH_OPERATION_REVERT:
            return "revert";
        default:
            return "unknown";
    }
}

static gboolean
peak_detach_controller_operation_is_valid(PeakDetachOperation operation)
{
    switch (operation) {
        case PEAK_DETACH_OPERATION_ATTACH:
        case PEAK_DETACH_OPERATION_DETACH:
        case PEAK_DETACH_OPERATION_REATTACH:
        case PEAK_DETACH_OPERATION_SHUTDOWN:
        case PEAK_DETACH_OPERATION_REPLACE:
        case PEAK_DETACH_OPERATION_REVERT:
            return TRUE;
        default:
            return FALSE;
    }
}

static gboolean
peak_detach_controller_validate_request(const PeakDetachRequest* request,
                                        PeakDetachStatus* status_out)
{
    if (request == NULL ||
        request->interceptor == NULL ||
        request->function_address == NULL ||
        !peak_detach_controller_operation_is_valid(request->operation)) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }
    if (request->operation != PEAK_DETACH_OPERATION_REPLACE &&
        request->operation != PEAK_DETACH_OPERATION_REVERT &&
        request->listener == NULL) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

const char*
peak_detach_controller_status_string(PeakDetachStatus status)
{
    switch (status) {
        case PEAK_DETACH_STATUS_SAFE:
            return "safe";
        case PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED:
            return "compatibility-allowed";
        case PEAK_DETACH_STATUS_DISABLED:
            return "disabled";
        case PEAK_DETACH_STATUS_UNSUPPORTED:
            return "unsupported";
        case PEAK_DETACH_STATUS_MISSING_GUM_API:
            return "missing-gum-api";
        case PEAK_DETACH_STATUS_PERMISSION_DENIED:
            return "permission-denied";
        case PEAK_DETACH_STATUS_TIMEOUT:
            return "timeout";
        case PEAK_DETACH_STATUS_CLASSIFY_FAILED:
            return "classify-failed";
        case PEAK_DETACH_STATUS_ERROR:
            return "error";
        case PEAK_DETACH_STATUS_FILESYSTEM_STAT_BUSY:
            return "filesystem-stat-busy";
        default:
            return "unknown";
    }
}

static __thread PeakDetachFailureDetail last_failure_detail = { "none", 0, 0, 0 };

static void
peak_detach_controller_clear_failure_detail(void)
{
    last_failure_detail.reason = "none";
    last_failure_detail.tid = 0;
    last_failure_detail.pc = 0;
    last_failure_detail.aux = 0;
}

static void
peak_detach_controller_note_failure_detail(const char* reason,
                                           long tid,
                                           uintptr_t pc,
                                           uintptr_t aux)
{
    last_failure_detail.reason = reason != NULL ? reason : "unknown";
    last_failure_detail.tid = tid;
    last_failure_detail.pc = pc;
    last_failure_detail.aux = aux;
}

const PeakDetachFailureDetail*
peak_detach_controller_last_failure_detail(void)
{
    return &last_failure_detail;
}

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
static int64_t
peak_detach_controller_io_now(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return -1;
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t
peak_detach_controller_io_deadline(void)
{
    int64_t now = peak_detach_controller_io_now();
    return now < 0 ? -1 : now + PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS;
}

static gboolean
peak_detach_controller_read_exact(int fd, void* buffer, size_t size,
                                  int64_t deadline)
{
    char* cursor = (char*)buffer;
    size_t done = 0;

    while (done < size) {
        if (!peak_detach_controller_wait_fd(fd, POLLIN, deadline)) {
            return FALSE;
        }
        ssize_t n = read(fd, cursor + done, size - done);
        if (n == 0) {
            errno = EPIPE;
            return FALSE;
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return FALSE;
        }
        done += (size_t)n;
    }

    return TRUE;
}

static gboolean
peak_detach_controller_write_exact(int fd, const void* buffer, size_t size,
                                   int64_t deadline)
{
    const char* cursor = (const char*)buffer;
    size_t done = 0;

    while (done < size) {
        if (!peak_detach_controller_wait_fd(fd, POLLOUT, deadline)) {
            return FALSE;
        }
        ssize_t n = send(fd, cursor + done, size - done, MSG_NOSIGNAL);
        if (n < 0 && (errno == EPERM || errno == ENOTSOCK)) {
            n = write(fd, cursor + done, size - done);
        }
        if (n == 0) {
            errno = EPIPE;
            return FALSE;
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return FALSE;
        }
        done += (size_t)n;
    }

    return TRUE;
}

static gboolean
peak_detach_controller_wait_fd(int fd, short events, int64_t deadline)
{
    struct pollfd pfd = {
        .fd = fd,
        .events = events,
        .revents = 0
    };

    if (deadline < 0) {
        return FALSE;
    }
    for (;;) {
        int64_t now = peak_detach_controller_io_now();
        if (now < 0) {
            return FALSE;
        }
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return FALSE;
        }
        int ret = poll(&pfd, 1, (int)(deadline - now));

        if (ret > 0) {
            if ((pfd.revents & events) != 0) {
                return TRUE;
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                errno = EPIPE;
                return FALSE;
            }
            errno = EAGAIN;
            return FALSE;
        }
        if (ret == 0) {
            errno = ETIMEDOUT;
            return FALSE;
        }
        if (errno == EINTR) {
            continue;
        }
        return FALSE;
    }
}

static PeakDetachStatus
peak_detach_controller_errno_status(void)
{
    if (errno == ETIMEDOUT) {
        return PEAK_DETACH_STATUS_TIMEOUT;
    }
    if (errno == EACCES || errno == EPERM) {
        return PEAK_DETACH_STATUS_PERMISSION_DENIED;
    }
    return PEAK_DETACH_STATUS_ERROR;
}

static PeakDetachStatus
peak_detach_controller_helper_status_to_detach_status(uint32_t helper_status)
{
    switch ((PeakDetachHelperStatus)helper_status) {
        case PEAK_DETACH_HELPER_STATUS_OK:
            return PEAK_DETACH_STATUS_SAFE;
        case PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED:
            return PEAK_DETACH_STATUS_PERMISSION_DENIED;
        case PEAK_DETACH_HELPER_STATUS_UNSUPPORTED:
        case PEAK_DETACH_HELPER_STATUS_THREAD_LIMIT:
            return PEAK_DETACH_STATUS_UNSUPPORTED;
        case PEAK_DETACH_HELPER_STATUS_TIMEOUT:
            return PEAK_DETACH_STATUS_TIMEOUT;
        case PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED:
            return PEAK_DETACH_STATUS_ERROR;
        case PEAK_DETACH_HELPER_STATUS_PROTOCOL_ERROR:
        case PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR:
        case PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR:
        default:
            return PEAK_DETACH_STATUS_ERROR;
    }
}

static void __attribute__((noreturn))
peak_detach_controller_mark_helper_fatal(const char* reason,
                                         PeakDetachStatus status)
{
    /* A peer may still own libc/stdio locks. Even a nonblocking diagnostic
     * changes the application's shared stderr descriptor status and can
     * block on some filesystems. Do not invoke the application's _exit
     * interposer (fork reporting) or any I/O on a fatal release path. */
    (void)reason;
    (void)status;
#ifdef PEAK_ENABLE_TEST_HOOKS
    /* The explicit test fixture supplies an isolated reason witness. No
     * production build invokes a diagnostic callback. */
    extern void peak_test_fatal_release(const char*, PeakDetachStatus)
        __attribute__((weak));
    if (peak_test_fatal_release != NULL)
        peak_test_fatal_release(reason, status);
#endif
#if defined(__linux__) && defined(__x86_64__)
    long ignored;
    __asm__ volatile("syscall" : "=a"(ignored)
                     : "0"((long)SYS_exit_group), "D"(128L)
                     : "rcx", "r11", "memory");
#elif defined(__linux__) && defined(__aarch64__)
    (void)peak_aarch64_raw_syscall6_raw(SYS_exit_group,128,0,0,0,0,0);
#endif
    /* No errno conversion or libc fallback if exit_group is rejected. */
    __builtin_trap();
}

static gboolean
peak_detach_controller_store_helper_path(const char* path)
{
    if (path == NULL || path[0] == '\0') {
        return FALSE;
    }
    if (g_strlcpy(resolved_helper_path,
                  path,
                  sizeof(resolved_helper_path)) >=
        sizeof(resolved_helper_path)) {
        resolved_helper_path[0] = '\0';
        return FALSE;
    }
    return TRUE;
}

static gboolean
peak_detach_controller_env_should_strip(const char* entry)
{
    return g_str_has_prefix(entry, "LD_PRELOAD=") ||
           g_str_has_prefix(entry, "LD_AUDIT=") ||
           g_str_has_prefix(entry, "PEAK_");
}

static char**
peak_detach_controller_snapshot_helper_env(void)
{
    size_t count = 0;
    size_t kept = 0;
    static const char helper_exec_chain_env[] = "PEAK_EXEC_CHAIN=0";

    if (environ == NULL) {
        return NULL;
    }

    while (environ[count] != NULL) {
        count++;
    }

    char** helper_env = calloc(count + 2, sizeof(*helper_env));
    if (helper_env == NULL) {
        return NULL;
    }

    for (size_t i = 0; i < count; i++) {
        if (!peak_detach_controller_env_should_strip(environ[i])) {
            helper_env[kept] = strdup(environ[i]);
            if (helper_env[kept] == NULL) {
                for (size_t j = 0; j < kept; j++) {
                    free(helper_env[j]);
                }
                free(helper_env);
                return NULL;
            }
            kept++;
        }
    }
    /* The helper is an internal control process, never an exec-chain target. */
    helper_env[kept] = strdup(helper_exec_chain_env);
    if (helper_env[kept] == NULL) {
        for (size_t j = 0; j < kept; j++) {
            free(helper_env[j]);
        }
        free(helper_env);
        return NULL;
    }
    kept++;
    helper_env[kept] = NULL;
    return helper_env;
}

static void
peak_detach_controller_init_helper_configuration_once(void)
{
    const char* path = g_getenv("PEAK_DETACH_HELPER");

    if (path != NULL && path[0] != '\0') {
        (void)peak_detach_controller_store_helper_path(path);
        configured_helper_env =
            peak_detach_controller_snapshot_helper_env();
        return;
    }

    Dl_info info;
    if (dladdr((void*)peak_detach_controller_init_helper_configuration_once,
               &info) != 0 &&
        info.dli_fname != NULL) {
        char lib_dir[PATH_MAX];
        char install_root[PATH_MAX];
        char candidate[PATH_MAX];

        if (g_strlcpy(lib_dir, info.dli_fname, sizeof(lib_dir)) <
            sizeof(lib_dir)) {
            char* slash = strrchr(lib_dir, '/');
            if (slash != NULL) {
                *slash = '\0';
                if (g_strlcpy(install_root,
                              lib_dir,
                              sizeof(install_root)) <
                    sizeof(install_root)) {
                    slash = strrchr(install_root, '/');
                    if (slash != NULL) {
                        *slash = '\0';
                        int length = snprintf(candidate,
                                              sizeof(candidate),
                                              "%s/bin/peak_detach_helper",
                                              install_root);
                        if (length > 0 &&
                            (size_t)length < sizeof(candidate) &&
                            access(candidate, X_OK) == 0 &&
                            peak_detach_controller_store_helper_path(
                                candidate)) {
                            configured_helper_env =
                                peak_detach_controller_snapshot_helper_env();
                            return;
                        }
                    }
                }
                int length = snprintf(candidate,
                                      sizeof(candidate),
                                      "%s/peak_detach_helper",
                                      lib_dir);
                if (length > 0 &&
                    (size_t)length < sizeof(candidate) &&
                    access(candidate, X_OK) == 0 &&
                    peak_detach_controller_store_helper_path(candidate)) {
                    configured_helper_env =
                        peak_detach_controller_snapshot_helper_env();
                    return;
                }
            }
        }
    }

#ifdef PEAK_INSTALL_DETACH_HELPER_PATH
    if (access(PEAK_INSTALL_DETACH_HELPER_PATH, X_OK) == 0 &&
        peak_detach_controller_store_helper_path(
            PEAK_INSTALL_DETACH_HELPER_PATH)) {
        configured_helper_env =
            peak_detach_controller_snapshot_helper_env();
        return;
    }
#endif

#ifdef PEAK_DEFAULT_DETACH_HELPER_PATH
    if (access(PEAK_DEFAULT_DETACH_HELPER_PATH, X_OK) == 0) {
        (void)peak_detach_controller_store_helper_path(
            PEAK_DEFAULT_DETACH_HELPER_PATH);
    }
#endif

    configured_helper_env = peak_detach_controller_snapshot_helper_env();
}

static void
peak_detach_controller_cache_helper_configuration(void)
{
    (void)pthread_once(&helper_configuration_initialized,
                       peak_detach_controller_init_helper_configuration_once);
}

static const char*
peak_detach_controller_helper_path(void)
{
    return resolved_helper_path[0] != '\0' ? resolved_helper_path : NULL;
}

#ifdef PEAK_DETACH_CONTROLLER_TEST_REFRESH_HELPER_ENV
static void
peak_detach_controller_free_helper_env_snapshot(char** helper_env)
{
    if (helper_env == NULL) {
        return;
    }
    for (size_t i = 0; helper_env[i] != NULL; i++) {
        free(helper_env[i]);
    }
    free(helper_env);
}
#endif

static char**
peak_detach_controller_helper_env(void)
{
#ifdef PEAK_DETACH_CONTROLLER_TEST_REFRESH_HELPER_ENV
    /*
     * The standalone controller test installs fake-helper controls after
     * process initialization.  This target-only switch is intentionally not
     * enabled for libpeak, even when the product is built with test hooks:
     * every libpeak build consumes only the immutable pre-MPI snapshot above.
     */
    peak_detach_controller_free_helper_env_snapshot(configured_helper_env);
    configured_helper_env = peak_detach_controller_snapshot_helper_env();
#endif
    return configured_helper_env;
}

#if defined(PEAK_ATTACH_RUNTIME)
/* A running MPI process may already have registered an atfork handler
 * that aborts on fork, e.g. libfabric's EFA provider. Spawn only the helper
 * executable, with no application callbacks in the new process. */
static int
peak_detach_controller_spawn_helper(pid_t* pid, const char* path,
                                    char* const argv[], char* const env[],
                                    const int sockets[2])
{
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0)
        return error;

    error = posix_spawn_file_actions_addclose(&actions, sockets[0]);
    if (error == 0)
        error = posix_spawn_file_actions_adddup2(
            &actions, sockets[1], PEAK_DETACH_HELPER_PROTOCOL_FD);
    if (error == 0 && sockets[1] != PEAK_DETACH_HELPER_PROTOCOL_FD)
        error = posix_spawn_file_actions_addclose(&actions, sockets[1]);
#if defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
    if (error == 0)
        error = posix_spawn_file_actions_addclosefrom_np(
            &actions, PEAK_DETACH_HELPER_PROTOCOL_FD + 1);
#endif
#endif
    if (error == 0)
        error = posix_spawn(pid, path, &actions, NULL, argv, env);
    posix_spawn_file_actions_destroy(&actions);
    return error;
}
#elif defined(PEAK_HAVE_GUM_PEAK_PC_API)
static void
peak_detach_controller_child_close_inherited_fds(int protocol_fd)
{
    if (protocol_fd != PEAK_DETACH_HELPER_PROTOCOL_FD) {
        if (dup2(protocol_fd, PEAK_DETACH_HELPER_PROTOCOL_FD) < 0) {
            _exit(127);
        }
        peak_detach_controller_raw_close(protocol_fd);
        protocol_fd = PEAK_DETACH_HELPER_PROTOCOL_FD;
    }

#ifdef SYS_close_range
    (void)syscall(SYS_close_range,
                  (unsigned int)(PEAK_DETACH_HELPER_PROTOCOL_FD + 1),
                  ~0U,
                  0);
#endif
    (void)protocol_fd;
}
#endif

static void
peak_detach_controller_close_helper(void)
{
    pid_t pid = helper_pid;

    if (helper_fd >= 0) {
        peak_detach_controller_raw_close(helper_fd);
        helper_fd = -1;
    }
    helper_owner_pid = -1;

    if (pid > 0) {
        int status = 0;

        for (unsigned int attempt = 0; attempt < 50; attempt++) {
            pid_t waited = waitpid(pid, &status, WNOHANG);
            if (waited == pid || (waited < 0 && errno == ECHILD)) {
                helper_pid = -1;
                return;
            }
            usleep(1000);
        }

        kill(pid, SIGTERM);
        for (unsigned int attempt = 0; attempt < 100; attempt++) {
            pid_t waited = waitpid(pid, &status, WNOHANG);
            if (waited == pid || (waited < 0 && errno == ECHILD)) {
                helper_pid = -1;
                return;
            }
            usleep(1000);
        }

        kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
        helper_pid = -1;
    }
}

static gboolean
peak_detach_controller_ensure_helper(PeakDetachStatus* status_out)
{
    const char* path;
    int sockets[2];
    char fd_arg[32];
    char** helper_env;
    pid_t pid;
    PeakDetachHelperResponse handshake;

    peak_detach_controller_reset_inherited_helper_if_needed();
    memset(&handshake, 0, sizeof(handshake));
    if (helper_fd >= 0 && helper_pid > 0) {
        return TRUE;
    }
    if (helper_warmup_failed && !helper_warmup_active) {
        if (status_out != NULL) {
            *status_out = helper_warmup_status;
        }
        return FALSE;
    }

    if (!peak_detach_controller_thread_creation_gate_installed()
#ifdef PEAK_ATTACH_RUNTIME
        && !peak_pthread_bootstrap_active
#endif
    ) {
        if (!warned_helper_gate_unavailable) {
            warned_helper_gate_unavailable = TRUE;
            g_printerr("[peak] strict helper detach requested, but pthread_create interception is not installed; refusing helper-backed physical mutation\n");
        }
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }

    path = peak_detach_controller_helper_path();
    if (path == NULL || access(path, X_OK) != 0) {
        if (!warned_helper_unavailable) {
            warned_helper_unavailable = TRUE;
            g_printerr("[peak] strict safe detach requested, but detach helper is unavailable; set PEAK_DETACH_HELPER to an executable helper\n");
        }
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }

    helper_env = peak_detach_controller_helper_env();
    if (helper_env == NULL) {
        peak_detach_controller_note_failure_detail(
            "helper-env-build",
            0,
            (uintptr_t)errno,
            0);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    int socket_type = SOCK_STREAM;
#ifdef PEAK_ATTACH_RUNTIME
    socket_type |= SOCK_CLOEXEC;
#endif
    if (socketpair(AF_UNIX, socket_type, 0, sockets) != 0) {
        peak_detach_controller_note_failure_detail(
            "helper-socketpair",
            0,
            (uintptr_t)errno,
            0);
        if (status_out != NULL) {
            *status_out = errno == EACCES || errno == EPERM ?
                PEAK_DETACH_STATUS_PERMISSION_DENIED :
                PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    /* Readiness does not guarantee a large send finishes without blocking. */
    if (fcntl(sockets[0], F_SETFL, O_NONBLOCK) < 0) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        peak_detach_controller_note_failure_detail(
            "helper-socket-nonblocking", 0, (uintptr_t)errno, 0);
        peak_detach_controller_raw_close(sockets[0]);
        peak_detach_controller_raw_close(sockets[1]);
        if (status_out != NULL) {
            *status_out = status;
        }
        return FALSE;
    }

    snprintf(fd_arg, sizeof(fd_arg), "%d", PEAK_DETACH_HELPER_PROTOCOL_FD);
#ifdef PEAK_ATTACH_RUNTIME
    char* const helper_argv[] = { (char*)path, fd_arg, NULL };
    int spawn_error = peak_detach_controller_spawn_helper(
        &pid, path, helper_argv, helper_env, sockets);
    if (spawn_error != 0) {
        peak_detach_controller_note_failure_detail(
            "helper-spawn", 0, (uintptr_t)spawn_error, 0);
#else
    pid = fork();
    if (pid < 0) {
        peak_detach_controller_note_failure_detail(
            "helper-fork",
            0,
            (uintptr_t)errno,
            0);
#endif
        peak_detach_controller_raw_close(sockets[0]);
        peak_detach_controller_raw_close(sockets[1]);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

#ifndef PEAK_ATTACH_RUNTIME
    if (pid == 0) {
        char* const helper_argv[] = { (char*)path, fd_arg, NULL };
        peak_detach_controller_raw_close(sockets[0]);
        peak_detach_controller_child_close_inherited_fds(sockets[1]);
        execve(path, helper_argv, helper_env);
        _exit(127);
    }
#endif

    peak_detach_controller_raw_close(sockets[1]);
    helper_fd = sockets[0];
    helper_pid = pid;
    helper_owner_pid = getpid();

    int flags = fcntl(helper_fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(helper_fd, F_SETFD, flags | FD_CLOEXEC);
    }

#ifdef PR_SET_PTRACER
    if (prctl(PR_SET_PTRACER, helper_pid, 0, 0, 0) != 0 &&
        errno != EINVAL && errno != ENOSYS &&
        errno != EACCES && errno != EPERM) {
        peak_detach_controller_note_failure_detail(
            "helper-prctl",
            0,
            (uintptr_t)errno,
            0);
        peak_detach_controller_close_helper();
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }
#endif

    if (!peak_detach_controller_read_exact(helper_fd,
                                           &handshake,
                                           sizeof(handshake),
                                           peak_detach_controller_io_deadline()) ||
        handshake.magic != PEAK_DETACH_HELPER_MAGIC ||
        handshake.version != PEAK_DETACH_HELPER_VERSION ||
        handshake.status != PEAK_DETACH_HELPER_STATUS_OK) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        int child_status = 0;
        uintptr_t child_detail = (uintptr_t)errno;
        pid_t waited = helper_pid > 0 ?
            waitpid(helper_pid, &child_status, WNOHANG) : -1;
        if (waited == helper_pid) {
            child_detail = (uintptr_t)child_status;
        }
        peak_detach_controller_note_failure_detail(
            "helper-handshake",
            0,
            child_detail,
            (uintptr_t)handshake.status);
        peak_detach_controller_close_helper();
        if (status_out != NULL) {
            *status_out = status;
        }
        return FALSE;
    }

    return TRUE;
}

static gboolean
peak_detach_controller_send_helper_command(PeakDetachHelperCommand command,
                                           uint32_t instruction_count,
                                           PeakDetachHelperInstruction* instructions,
                                           gboolean close_on_io_failure,
                                           PeakDetachStatus* status_out)
{
    PeakDetachHelperRequest request = {
        .magic = PEAK_DETACH_HELPER_MAGIC,
        .version = PEAK_DETACH_HELPER_VERSION,
        .command = (uint32_t)command,
        .pid = (int32_t)getpid(),
        .controller_tid = (int32_t)syscall(SYS_gettid),
        .instruction_count = instruction_count
    };
    PeakDetachHelperResponse response;
    int64_t deadline = peak_detach_controller_io_deadline();

    if (helper_fd < 0 ||
        !peak_detach_controller_write_exact(helper_fd, &request, sizeof(request), deadline) ||
        (instruction_count > 0 &&
         !peak_detach_controller_write_exact(helper_fd,
                                             instructions,
                                             sizeof(instructions[0]) * instruction_count,
                                             deadline)) ||
        !peak_detach_controller_read_exact(helper_fd, &response, sizeof(response), deadline) ||
        response.magic != PEAK_DETACH_HELPER_MAGIC ||
        response.version != PEAK_DETACH_HELPER_VERSION) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        if (close_on_io_failure) {
            peak_detach_controller_close_helper();
        } else {
            peak_detach_controller_mark_helper_fatal("held helper protocol failure",
                                                     status);
        }
        if (status_out != NULL) {
            *status_out = status;
        }
        return FALSE;
    }

    if (response.status != PEAK_DETACH_HELPER_STATUS_OK) {
        if (response.status == PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED) {
            peak_detach_controller_mark_helper_fatal("stop cleanup failure",
                                                     PEAK_DETACH_STATUS_ERROR);
        }
        if (command == PEAK_DETACH_HELPER_CMD_EVACUATE) {
            /* These valid pre-mutation errors are returned only after the
             * helper has released every stopped peer. Reopen query admission
             * as well; both single and batch callers discard this hold. */
            switch ((PeakDetachHelperStatus)response.status) {
                case PEAK_DETACH_HELPER_STATUS_UNSUPPORTED:
                case PEAK_DETACH_HELPER_STATUS_PERMISSION_DENIED:
                case PEAK_DETACH_HELPER_STATUS_THREAD_LIMIT:
                case PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR:
                case PEAK_DETACH_HELPER_STATUS_REGISTER_ERROR:
                case PEAK_DETACH_HELPER_STATUS_TIMEOUT:
                    peak_filesystem_stat_guard_resume();
                    break;
                default:
                    /* Protocol/unknown replies do not prove peer release. */
                    peak_detach_controller_mark_helper_fatal(
                        "evacuate cleanup unproven", PEAK_DETACH_STATUS_ERROR);
            }
        }
        if (close_on_io_failure) {
            peak_detach_controller_close_helper();
        }
        if (status_out != NULL) {
            *status_out =
                peak_detach_controller_helper_status_to_detach_status(response.status);
        }
        return FALSE;
    }

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static gboolean
peak_detach_controller_send_evacuate(uint32_t instruction_count,
                                     PeakDetachHelperInstruction* instructions,
                                     PeakDetachStatus* status_out)
{
    return peak_detach_controller_send_helper_command(
        PEAK_DETACH_HELPER_CMD_EVACUATE,
        instruction_count,
        instructions,
        FALSE,
        status_out);
}

static gboolean
peak_detach_controller_send_resume(PeakDetachStatus* status_out)
{
    return peak_detach_controller_send_helper_command(
        PEAK_DETACH_HELPER_CMD_RESUME,
        0,
        NULL,
        FALSE,
        status_out);
}

static gboolean
peak_detach_controller_send_shutdown(gboolean close_on_io_failure,
                                     PeakDetachStatus* status_out)
{
    gboolean ok = peak_detach_controller_send_helper_command(
        PEAK_DETACH_HELPER_CMD_SHUTDOWN,
        0,
        NULL,
        close_on_io_failure,
        status_out);

    if (ok) {
        peak_detach_controller_close_helper();
    }
    return ok;
}

static gboolean
peak_detach_controller_stop_threads_impl(PeakDetachHelperThreadSnapshot* snapshots,
                                    uint32_t* snapshot_count_out,
                                    PeakDetachStatus* status_out)
{
    PeakDetachHelperRequest request = {
        .magic = PEAK_DETACH_HELPER_MAGIC,
        .version = PEAK_DETACH_HELPER_VERSION,
        .command = PEAK_DETACH_HELPER_CMD_STOP,
        .pid = (int32_t)getpid(),
        .controller_tid = (int32_t)syscall(SYS_gettid),
        .instruction_count = 0
    };
    PeakDetachHelperResponse response;
    int64_t deadline = peak_detach_controller_io_deadline();

    *snapshot_count_out = 0;

    if (!peak_detach_controller_write_exact(helper_fd, &request, sizeof(request), deadline)) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        peak_detach_controller_note_failure_detail(
            "helper-stop-write",
            0,
            (uintptr_t)errno,
            0);
        peak_detach_controller_close_helper();
        if (status_out != NULL) {
            *status_out = status;
        }
        return FALSE;
    }

    if (!peak_detach_controller_read_exact(helper_fd, &response, sizeof(response), deadline) ||
        response.magic != PEAK_DETACH_HELPER_MAGIC ||
        response.version != PEAK_DETACH_HELPER_VERSION) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        peak_detach_controller_note_failure_detail(
            "helper-stop-response",
            0,
            (uintptr_t)errno,
            0);
        peak_detach_controller_mark_helper_fatal("stop response failure", status);
    }

    if (response.status != PEAK_DETACH_HELPER_STATUS_OK) {
        PeakDetachStatus detach_status =
            peak_detach_controller_helper_status_to_detach_status(response.status);
        if (response.status == PEAK_DETACH_HELPER_STATUS_PTRACE_ERROR &&
            response.errno_value == EAGAIN) {
            detach_status = PEAK_DETACH_STATUS_TIMEOUT;
        }
        peak_detach_controller_note_failure_detail(
            "helper-stop-status",
            0,
            (uintptr_t)response.errno_value,
            (uintptr_t)response.status);
        if (response.status == PEAK_DETACH_HELPER_STATUS_RELEASE_FAILED) {
            peak_detach_controller_mark_helper_fatal("stop cleanup failure",
                                                     PEAK_DETACH_STATUS_ERROR);
        }
        if (status_out != NULL) {
            *status_out = detach_status;
        }
        return FALSE;
    }

    if (response.thread_count > PEAK_DETACH_HELPER_MAX_THREADS ||
        !peak_detach_controller_read_exact(helper_fd,
                                           snapshots,
                                           sizeof(snapshots[0]) * response.thread_count,
                                           deadline)) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        peak_detach_controller_mark_helper_fatal("stop snapshot failure", status);
    }

    *snapshot_count_out = response.thread_count;
    return TRUE;
}

static gboolean
peak_detach_controller_stop_threads(PeakDetachHelperThreadSnapshot* snapshots,
                                    uint32_t* snapshot_count_out,
                                    PeakDetachStatus* status_out)
{
    if (!peak_filesystem_stat_guard_try_stop()) {
        if (status_out != NULL) *status_out = PEAK_DETACH_STATUS_FILESYSTEM_STAT_BUSY;
        return FALSE;
    }
    gboolean ok = peak_detach_controller_stop_threads_impl(snapshots, snapshot_count_out, status_out);
    if (!ok) peak_filesystem_stat_guard_resume();
    return ok;
}

static gboolean
peak_detach_controller_signal_atomics_supported(void)
{
    return atomic_is_lock_free(&signal_epoch_counter) &&
           atomic_is_lock_free(&signal_backend_signum) &&
           atomic_is_lock_free(&signal_hold_epoch) &&
           atomic_is_lock_free(&signal_release_epoch) &&
           atomic_is_lock_free(&signal_wait_sequence) &&
           atomic_is_lock_free(&signal_slot_count) &&
           atomic_is_lock_free(&signal_receipts[0].state) &&
           atomic_is_lock_free(&signal_receipts[0].epoch) &&
           atomic_is_lock_free(&signal_receipts[0].tid) &&
           atomic_is_lock_free(&signal_receipts[0].signum) &&
           atomic_is_lock_free(&signal_slots[0].lifetime) &&
           atomic_is_lock_free(&current_slot_indices[0]) &&
           atomic_is_lock_free(&signal_slots[0].active_epoch) &&
           atomic_is_lock_free(&signal_slots[0].arrived_epoch) &&
           atomic_is_lock_free(&signal_slots[0].done_epoch) &&
           atomic_is_lock_free(&signal_slots[0].rewrite_epoch) &&
           atomic_is_lock_free(&signal_slots[0].rewrite_status) &&
           atomic_is_lock_free(&signal_slots[0].evacuate_epoch) &&
           atomic_is_lock_free(&signal_slots[0].evacuate_started_epoch) &&
           atomic_is_lock_free(&signal_slots[0].evacuation_trap_blocked) &&
           atomic_is_lock_free(&signal_slots[0].evacuated_epoch) &&
           atomic_is_lock_free(&signal_slots[0].evacuate_status) &&
           atomic_is_lock_free(&signal_slots[0].tid) &&
           atomic_is_lock_free(&signal_slots[0].pc) &&
           atomic_is_lock_free(&signal_slots[0].new_pc) &&
           atomic_is_lock_free(&signal_slots[0].evacuate_breakpoint_pc) &&
           peak_signal_policy_atomics_lock_free();
}

static gboolean
peak_detach_controller_signal_backend_supported(void)
{
#if defined(__linux__) && (defined(__x86_64__) || defined(__amd64__) || defined(__aarch64__))
    return peak_detach_controller_signal_atomics_supported();
#else
    return FALSE;
#endif
}

static gboolean
peak_detach_controller_signal_get_pc(void* context, uintptr_t* pc_out)
{
#if defined(__x86_64__) || defined(__amd64__)
    ucontext_t* uc = (ucontext_t*)context;
    if (uc == NULL || pc_out == NULL) {
        return FALSE;
    }
    *pc_out = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    return TRUE;
#elif defined(__aarch64__)
    ucontext_t* uc = (ucontext_t*)context;
    if (uc == NULL || pc_out == NULL) {
        return FALSE;
    }
    *pc_out = (uintptr_t)uc->uc_mcontext.pc;
    return TRUE;
#else
    (void)context;
    (void)pc_out;
    return FALSE;
#endif
}

static gboolean
peak_detach_controller_signal_set_pc(void* context, uintptr_t pc)
{
#if defined(__x86_64__) || defined(__amd64__)
    ucontext_t* uc = (ucontext_t*)context;
    if (uc == NULL) {
        return FALSE;
    }
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)pc;
    return TRUE;
#elif defined(__aarch64__)
    ucontext_t* uc = (ucontext_t*)context;
    if (uc == NULL) {
        return FALSE;
    }
    uc->uc_mcontext.pc = (unsigned long long)pc;
    return TRUE;
#else
    (void)context;
    (void)pc;
    return FALSE;
#endif
}

static gboolean
peak_detach_controller_signal_breakpoint_bytes(uint8_t* bytes, uint32_t* size_out)
{
#if defined(__x86_64__) || defined(__amd64__)
    if (bytes == NULL || size_out == NULL) {
        return FALSE;
    }
    bytes[0] = 0xcc;
    *size_out = 1;
    return TRUE;
#elif defined(__aarch64__)
    uint32_t brk = 0xd4200000u;
    if (bytes == NULL || size_out == NULL) {
        return FALSE;
    }
    memcpy(bytes, &brk, sizeof(brk));
    *size_out = (uint32_t)sizeof(brk);
    return TRUE;
#else
    (void)bytes;
    (void)size_out;
    return FALSE;
#endif
}

static gboolean
peak_detach_controller_signal_breakpoint_pc_matches(uintptr_t pc,
                                                    uintptr_t breakpoint_pc)
{
#if defined(__x86_64__) || defined(__amd64__)
    return pc == breakpoint_pc || pc == breakpoint_pc + 1u;
#elif defined(__aarch64__)
    return pc == breakpoint_pc || pc == breakpoint_pc + 4u;
#else
    (void)pc;
    (void)breakpoint_pc;
    return FALSE;
#endif
}

static gboolean
peak_detach_controller_signal_breakpoint_arch_supported(void)
{
    uint8_t bytes[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];
    uint32_t size = 0;

    return peak_detach_controller_signal_breakpoint_bytes(bytes, &size) &&
           size > 0 && size <= PEAK_DETACH_HELPER_MAX_PATCH_BYTES;
}

static gboolean
peak_detach_controller_signal_breakpoint_can_evac(void)
{
    return signal_breakpoint_supported &&
           peak_detach_controller_signal_breakpoint_arch_supported();
}

static gboolean
peak_detach_controller_signal_instruction_range_contains(uint64_t address,
                                                         uint32_t size,
                                                         uintptr_t pc)
{
    uint64_t end = address + (uint64_t)size;

    return address != 0 && size > 0 && end >= address &&
           (uint64_t)pc >= address && (uint64_t)pc < end;
}

static gboolean
peak_detach_controller_signal_handler_is_installed(int signum,
                                                   gboolean* protective)
{
    struct sigaction current;
    memset(&current, 0, sizeof(current));
    peak_signal_policy_enter_internal();
    int rc = sigaction(signum, NULL, &current);
    peak_signal_policy_leave_internal();
    gboolean installed = rc == 0 &&
        (current.sa_flags & SA_SIGINFO) != 0 &&
        current.sa_sigaction == peak_detach_controller_signal_handler;
    if (protective != NULL)
        *protective = !installed && rc == 0 &&
            peak_signal_policy_is_protective_handler(&current);
    return installed;
}

static gboolean
peak_detach_controller_signal_trap_handler_is_installed(void)
{
    if (!signal_trap_handler_installed) {
        return FALSE;
    }

    struct sigaction current;
    memset(&current, 0, sizeof(current));
    peak_signal_policy_enter_internal();
    int rc = sigaction(SIGTRAP, NULL, &current);
    peak_signal_policy_leave_internal();
    return rc == 0 &&
           (current.sa_flags & SA_SIGINFO) != 0 &&
           current.sa_sigaction == peak_detach_controller_signal_trap_handler;
}

static int
peak_detach_controller_signal_tid_blocks_reserved(pid_t tid)
{
    const unsigned int max_attempts = 100;

    for (unsigned int attempt = 0; attempt < max_attempts; attempt++) {
        int blocked = peak_detach_controller_signal_tid_blocks_reserved_once(tid);
        if (blocked <= 0) {
            return blocked;
        }
        usleep(1000);
    }
    return 1;
}

static int
peak_detach_controller_signal_tid_is_gone(pid_t tid)
{
    return syscall(SYS_tgkill, getpid(), tid, 0) != 0 && errno == ESRCH;
}

/* These procfs reads also run after STOP has parked application threads.
 * Avoid stdio and directory streams, which can acquire the libc heap lock. */
static int
peak_detach_controller_open_proc(const char* path, int flags)
{
    int fd;
    do {
        fd = (int)peak_exec_raw_syscall6(SYS_openat, AT_FDCWD,
            (long)(uintptr_t)path, O_RDONLY | O_CLOEXEC | flags, 0, 0, 0);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static long
peak_detach_controller_read_proc(long syscall_number, int fd, void* buffer, size_t size)
{
    long count;
    do {
        count = peak_exec_raw_syscall6(syscall_number, fd,
            (long)(uintptr_t)buffer, size, 0, 0, 0);
    } while (count < 0 && errno == EINTR);
    return count;
}

static int
peak_detach_controller_parse_blocked_mask(const char* line, size_t length,
                                          int signum)
{
    size_t i = 7; /* Skip "SigBlk:". */
    while (i < length && (line[i] == ' ' || line[i] == '\t'))
        i++;

    uint64_t mask = 0;
    size_t digits = length - i;
    if (digits == 0 || digits > 16)
        return -1;
    for (; i < length; i++) {
        unsigned char c = line[i];
        unsigned int digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return -1;
        mask = (mask << 4) | digit;
    }
    return (mask & (UINT64_C(1) << (signum - 1))) != 0;
}

static int
peak_detach_controller_signal_tid_blocks_reserved_once(pid_t tid)
{
    int signum = peak_detach_controller_signal_backend_signum_load();
    if (signum <= 0 || signum > 64 || tid <= 0)
        return -1;

    /* A Linux TID fits in ten decimal digits. Build the path without stdio
     * because this function also runs during late thread admission. */
    char path[sizeof("/proc/self/task/") + 10 + sizeof("/status") - 1] =
        "/proc/self/task/";
    char digits[10];
    size_t count_digits = 0;
    for (unsigned int value = (unsigned int)tid; value != 0; value /= 10)
        digits[count_digits++] = '0' + value % 10;
    char* next = path + sizeof("/proc/self/task/") - 1;
    while (count_digits != 0)
        *next++ = digits[--count_digits];
    memcpy(next, "/status", sizeof("/status"));
    int fd = peak_detach_controller_open_proc(path, 0);
    if (fd < 0)
        return peak_detach_controller_signal_tid_is_gone(tid) ? 0 : -1;

    char buffer[1024];
    char line[64];
    size_t length = 0;
    gboolean truncated = FALSE;
    int blocked = -1;
    long count;
    while ((count = peak_detach_controller_read_proc(SYS_read, fd,
                                                    buffer, sizeof(buffer))) > 0) {
        const char* cursor = buffer;
        const char* end = buffer + count;
        while (cursor < end) {
            const char* newline = memchr(cursor, '\n', end - cursor);
            size_t part = (newline != NULL ? newline : end) - cursor;
            /* Keep only the prefix of unrelated long lines (e.g. Groups). */
            size_t copied = MIN(part, sizeof(line) - length);
            memcpy(line + length, cursor, copied);
            length += copied;
            truncated |= part != copied;
            if (newline == NULL)
                break;
            if (length >= 7 && memcmp(line, "SigBlk:", 7) == 0) {
                if (!truncated)
                    blocked = peak_detach_controller_parse_blocked_mask(line, length, signum);
                goto done;
            }
            length = 0;
            truncated = FALSE;
            cursor = newline + 1;
        }
    }
done:
    (void)peak_exec_raw_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
    if (blocked < 0 && peak_detach_controller_signal_tid_is_gone(tid))
        return 0;
    return blocked;
}

static PeakDetachSignalSlot*
peak_detach_controller_current_slot_at(uint32_t index)
{
    /* Only the controller publishes indices, always within the fixed pool. */
    uint32_t physical = atomic_load_explicit(&current_slot_indices[index], memory_order_acquire);
    return &signal_slots[physical];
}

static void
peak_detach_controller_signal_slot_close(PeakDetachSignalSlot* slot)
{
    (void)atomic_fetch_and_explicit(&slot->lifetime, ~PEAK_SIGNAL_SLOT_OPEN,
                                    memory_order_acq_rel);
}

static void
peak_detach_controller_signal_slot_unpin(PeakDetachSignalSlot* slot)
{
    (void)atomic_fetch_sub_explicit(&slot->lifetime, PEAK_SIGNAL_SLOT_READER,
                                   memory_order_release);
    /* The caller must not access this slot again after dropping its pin. */
}

static void
peak_detach_controller_signal_slots_after_fork_child(void)
{
    if (signal_slot_next_ticket == 1) {
        return;
    }
    /* An application handler may fork while interrupting a pinned PEAK frame.
     * Its calling thread's old frames survive in the child; close but retain
     * their tags/readers. Other parent threads and their frames do not survive.
     * Rebind only its closed copied owner TID so a nested repeated fork also
     * preserves those frames. Pinned handlers never reread that identity. */
    pid_t child_tid = (pid_t)peak_exec_raw_syscall6(SYS_gettid, 0, 0, 0, 0, 0, 0);
    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        PeakDetachSignalSlot* slot = &signal_slots[i];
        peak_detach_controller_signal_slot_close(slot);
        if (atomic_load_explicit(&slot->tid, memory_order_relaxed) != atfork_calling_tid) {
            atomic_store_explicit(&slot->lifetime, 0, memory_order_relaxed);
        } else {
            atomic_store_explicit(&slot->tid, (int)child_tid, memory_order_relaxed);
        }
    }
    atomic_store_explicit(&signal_slot_count, 0, memory_order_release);
    atomic_store_explicit(&signal_hold_epoch, 0, memory_order_release);
    atomic_store_explicit(&signal_release_epoch, 0, memory_order_release);
    peak_detach_controller_signal_wake_release_waiters();
}

static PeakDetachSignalSlot*
peak_detach_controller_signal_find_slot(pid_t tid, int epoch)
{
    uint32_t count = atomic_load_explicit(&signal_slot_count, memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        if ((atomic_load_explicit(&slot->lifetime, memory_order_acquire) & PEAK_SIGNAL_SLOT_OPEN) != 0 &&
            atomic_load_explicit(&slot->active_epoch, memory_order_acquire) == epoch &&
            atomic_load_explicit(&slot->tid, memory_order_acquire) == (int)tid) {
            return slot;
        }
    }
    return NULL;
}

static PeakDetachSignalSlot*
peak_detach_controller_signal_pin_slot(pid_t tid, int epoch)
{
    uint32_t count = atomic_load_explicit(&signal_slot_count, memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        uint64_t state = atomic_load_explicit(&slot->lifetime, memory_order_acquire);
        if ((state & PEAK_SIGNAL_SLOT_OPEN) == 0 ||
            (state & PEAK_SIGNAL_SLOT_READERS) == PEAK_SIGNAL_SLOT_READERS ||
            atomic_load_explicit(&slot->active_epoch, memory_order_relaxed) != epoch ||
            atomic_load_explicit(&slot->tid, memory_order_relaxed) != (int)tid) {
            continue;
        }
#ifdef PEAK_ENABLE_TEST_HOOKS
        extern void peak_test_signal_slot_before_pin(int, pid_t, void*) __attribute__((weak));
        if (peak_test_signal_slot_before_pin != NULL) {
            int saved_errno = errno;
            peak_test_signal_slot_before_pin(epoch, tid, slot);
            errno = saved_errno;
        }
#endif
        /* One strong CAS only. A close/reuse or competing reader makes this
         * attempt abandon the entry, never retry into a different allocation. */
        if (!atomic_compare_exchange_strong_explicit(&slot->lifetime, &state,
                                                     state + PEAK_SIGNAL_SLOT_READER,
                                                     memory_order_acq_rel,
                                                     memory_order_acquire)) {
            continue;
        }
#ifdef PEAK_ENABLE_TEST_HOOKS
        extern void peak_test_signal_slot_after_pin(int, pid_t, void*) __attribute__((weak));
        if (peak_test_signal_slot_after_pin != NULL) {
            int saved_errno = errno;
            peak_test_signal_slot_after_pin(epoch, tid, slot);
            errno = saved_errno;
        }
#endif
        return slot;
    }
    return NULL;
}

static PeakDetachSignalSlot*
peak_detach_controller_signal_alloc_slot(pid_t tid, int epoch)
{
    PeakDetachSignalSlot* slot = peak_detach_controller_signal_find_slot(tid, epoch);
    if (slot != NULL) {
        return slot;
    }
    const char* failure_reason = "signal-slot-capacity";
    if (signal_slot_next_ticket > (UINT64_MAX >> 16)) {
        failure_reason = "signal-slot-ticket-exhausted";
        goto fail;
    }
    uint32_t count = atomic_load_explicit(&signal_slot_count, memory_order_acquire);
    uint32_t position = count;
    for (uint32_t i = 0; i < count; i++) {
        PeakDetachSignalSlot* current = peak_detach_controller_current_slot_at(i);
        if ((atomic_load_explicit(&current->lifetime, memory_order_acquire) & PEAK_SIGNAL_SLOT_OPEN) == 0 ||
            atomic_load_explicit(&current->active_epoch, memory_order_relaxed) != epoch) {
            position = i;
            break;
        }
    }
    if (position >= PEAK_DETACH_HELPER_MAX_THREADS) {
        goto fail;
    }
    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        slot = &signal_slots[i];
        uint64_t state = atomic_load_explicit(&slot->lifetime, memory_order_acquire);
        if ((state & (PEAK_SIGNAL_SLOT_OPEN | PEAK_SIGNAL_SLOT_READERS)) != 0) {
            continue;
        }
        /* Preserve an injective current map: a reusable physical slot may
         * already occupy a different inactive map position. Reuse that entry. */
        for (uint32_t j = 0; j < count; j++) {
            if (atomic_load_explicit(&current_slot_indices[j], memory_order_relaxed) == i) {
                position = j;
                break;
            }
        }
        /* Closed+unpinned storage may be reused. Identity remains atomic for
         * a delayed pre-pin reader, whose old tagged CAS must now fail. */
        atomic_store_explicit(&slot->arrived_epoch, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->done_epoch, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->rewrite_epoch, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->rewrite_status, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->evacuate_epoch, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->evacuate_started_epoch, 0, memory_order_relaxed);
        slot->pre_evacuation_mask = 0;
        atomic_store_explicit(&slot->evacuation_trap_blocked, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->evacuated_epoch, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->evacuate_status, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->pc, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->new_pc, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->evacuate_breakpoint_pc, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->tid, (int)tid, memory_order_relaxed);
        atomic_store_explicit(&slot->active_epoch, epoch, memory_order_relaxed);
        uint64_t tag = signal_slot_next_ticket++ << 16;
        atomic_store_explicit(&slot->lifetime, tag | PEAK_SIGNAL_SLOT_OPEN, memory_order_release);
        atomic_store_explicit(&current_slot_indices[position], i, memory_order_release);
        if (position == count) {
            atomic_store_explicit(&signal_slot_count, count + 1, memory_order_release);
        }
#ifdef PEAK_ENABLE_TEST_HOOKS
        extern void peak_test_signal_slot_published(int, pid_t, uint32_t, void*) __attribute__((weak));
        if (peak_test_signal_slot_published != NULL) {
            int saved_errno = errno;
            peak_test_signal_slot_published(epoch, tid, i, slot);
            errno = saved_errno;
        }
#endif
        return slot;
    }
fail:
    peak_detach_controller_note_failure_detail(failure_reason, (long)tid,
        (uintptr_t)peak_detach_controller_signal_backend_signum_load(), (uintptr_t)epoch);
    return NULL;
}



#ifdef PEAK_ENABLE_TEST_HOOKS
/* Atomic diagnostic snapshot only; no allocation or slot state mutation. */
int peak_detach_controller_test_slot_payload(void* address, uint64_t* values)
{
    PeakDetachSignalSlot* slot = address;
    int index = (int)(slot - signal_slots);
    if (index < 0 || index >= PEAK_DETACH_HELPER_MAX_THREADS) return -1;
    if (values == NULL) return index;
    values[0] = (uint64_t)atomic_load_explicit(&slot->active_epoch, memory_order_acquire);
    values[1] = (uint64_t)atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire);
    values[2] = (uint64_t)atomic_load_explicit(&slot->done_epoch, memory_order_acquire);
    values[3] = (uint64_t)atomic_load_explicit(&slot->rewrite_epoch, memory_order_acquire);
    values[4] = (uint64_t)atomic_load_explicit(&slot->rewrite_status, memory_order_acquire);
    values[5] = (uint64_t)atomic_load_explicit(&slot->evacuate_epoch, memory_order_acquire);
    values[6] = (uint64_t)atomic_load_explicit(&slot->evacuate_started_epoch, memory_order_acquire);
    values[7] = (uint64_t)atomic_load_explicit(&slot->evacuated_epoch, memory_order_acquire);
    values[8] = (uint64_t)atomic_load_explicit(&slot->evacuate_status, memory_order_acquire);
    values[9] = (uint64_t)atomic_load_explicit(&slot->tid, memory_order_acquire);
    values[10] = atomic_load_explicit(&slot->pc, memory_order_acquire);
    values[11] = atomic_load_explicit(&slot->new_pc, memory_order_acquire);
    values[12] = atomic_load_explicit(&slot->evacuate_breakpoint_pc, memory_order_acquire);
    return index;
}
#endif

static void
peak_detach_controller_signal_wait_event(int expected_sequence)
{
#if defined(__linux__)
    const struct timespec failsafe_timeout = {
        .tv_sec = 1,
        .tv_nsec = 0,
    };
    int saved_errno = errno;

#ifdef PEAK_ENABLE_TEST_HOOKS
    (void)atomic_fetch_add_explicit(&signal_test_wait_count,
                                    1,
                                    memory_order_release);
#endif

    /*
     * The event sequence is changed before every release or evacuation wake.
     * This makes a wake that races the wait visible through the futex value,
     * so normal waits are event-driven instead of polling every millisecond.
     * The long timeout is only a fail-safe for an unexpected lost wake or
     * restricted futex implementation. EINTR, EAGAIN, and ETIMEDOUT are all
     * rechecked by the caller's predicate.
     */
    (void)peak_exec_raw_syscall6(
        SYS_futex,
        (long)(uintptr_t)peak_detach_controller_signal_wait_futex_word(),
        FUTEX_WAIT | FUTEX_PRIVATE_FLAG,
        expected_sequence,
        (long)(uintptr_t)&failsafe_timeout,
        0,
        0);
    errno = saved_errno;
#else
    (void)expected_sequence;
#endif
}

static void
peak_detach_controller_signal_wake_release_waiters(void)
{
#if defined(__linux__)
    int saved_errno = errno;

    (void)atomic_fetch_add_explicit(&signal_wait_sequence,
                                    1,
                                    memory_order_release);
    (void)peak_exec_raw_syscall6(
        SYS_futex,
        (long)(uintptr_t)peak_detach_controller_signal_wait_futex_word(),
        FUTEX_WAKE | FUTEX_PRIVATE_FLAG,
        INT_MAX,
        0,
        0,
        0);
    errno = saved_errno;
#endif
}

/* The controller owns the slot map. A handler pins its slot through the
 * wake, so recycling cannot race publication on this futex address. */
static void
peak_detach_controller_signal_publish_ack(_Atomic int* word, int epoch)
{
#if defined(__linux__)
    int saved_errno = errno;
#endif

    atomic_store_explicit(word, epoch, memory_order_release);
#if defined(__linux__)
    (void)peak_exec_raw_syscall6(SYS_futex, (long)(uintptr_t)word,
                                FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
    errno = saved_errno;
#endif
}

static void
peak_detach_controller_signal_wait_ack(_Atomic int* word)
{
#if defined(__linux__)
    const struct timespec timeout = { .tv_nsec = 1000000 };
    int saved_errno = errno;

    /* Each slot starts at zero. A concurrent publication before WAIT
     * changes the word so the controller cannot miss that wake. Keep the
     * old polling interval for deadline and exited-thread checks. */
    if (peak_exec_raw_syscall6(SYS_futex, (long)(uintptr_t)word,
                               FUTEX_WAIT_PRIVATE, 0,
                               (long)(uintptr_t)&timeout, 0, 0) == -1 &&
        errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) {
        usleep(1000);
    }
    errno = saved_errno;
#else
    (void)word;
    usleep(1000);
#endif
}

#ifdef PEAK_ENABLE_TEST_HOOKS
int
peak_detach_controller_test_signal_wait_sequence(void)
{
    return atomic_load_explicit(&signal_wait_sequence, memory_order_acquire);
}

int
peak_detach_controller_test_signal_wait_count(void)
{
    return atomic_load_explicit(&signal_test_wait_count, memory_order_acquire);
}

void
peak_detach_controller_test_wait_for_signal_event(int expected_sequence)
{
    while (atomic_load_explicit(&signal_wait_sequence,
                                memory_order_acquire) == expected_sequence) {
        peak_detach_controller_signal_wait_event(expected_sequence);
    }
}

void
peak_detach_controller_test_wake_signal_waiters(void)
{
    peak_detach_controller_signal_wake_release_waiters();
}
#endif

static gboolean
peak_detach_controller_signal_wait_for_release(PeakDetachSignalSlot* slot,
                                               int epoch,
                                               void* context,
                                               gboolean allow_evacuation)
{
    for (;;) {
        int expected_sequence =
            atomic_load_explicit(&signal_wait_sequence,
                                 memory_order_acquire);
        int expected_release_epoch =
            atomic_load_explicit(&signal_release_epoch, memory_order_acquire);
        if (expected_release_epoch == epoch ||
            atomic_load_explicit(&signal_hold_epoch, memory_order_acquire) != epoch) {
            break;
        }
        if (allow_evacuation &&
            atomic_load_explicit(&slot->evacuate_epoch, memory_order_acquire) == epoch) {
            ucontext_t* uc = context;
            /* Linux's sigreturn frame contains an 8-byte kernel mask, not
             * glibc's 128-byte sigset_t (which can overlap siginfo). */
            _Static_assert((NSIG - 1) / 8 == sizeof(uint64_t),
                           "signal evacuation requires a 64-bit kernel mask");
            memcpy(&slot->pre_evacuation_mask, &uc->uc_sigmask,
                   sizeof(slot->pre_evacuation_mask));
            /* Execute only the interrupted suffix while every asynchronous
             * application signal remains blocked except the temporary trap. */
            const uint64_t mask = UINT64_MAX & ~(UINT64_C(1) << (SIGTRAP - 1));
            memcpy(&uc->uc_sigmask, &mask, sizeof(mask));
            atomic_store_explicit(&slot->evacuate_started_epoch,
                                  epoch,
                                  memory_order_release);
            return FALSE;
        }
        peak_detach_controller_signal_wait_event(expected_sequence);
    }

    if (atomic_load_explicit(&signal_hold_epoch, memory_order_acquire) == epoch &&
        atomic_load_explicit(&slot->rewrite_epoch, memory_order_acquire) == epoch) {
        uintptr_t new_pc =
            atomic_load_explicit(&slot->new_pc, memory_order_acquire);
        gboolean rewrite_ok =
            peak_detach_controller_signal_set_pc(context, new_pc);
        atomic_store_explicit(&slot->rewrite_status,
                              rewrite_ok ? 1 : -1,
                              memory_order_release);
    }
    peak_detach_controller_signal_publish_ack(&slot->done_epoch, epoch);
    return TRUE;
}

/* The controller allocates and reclaims records under mutation_guard_mutex.
 * Handlers only add flags to the allocation ticket they first observed. Atomic
 * identities make readers safe if a completed allocation is reused. */
static uint64_t
peak_detach_controller_signal_receipt_tag(uint64_t state)
{
    return state & ~PEAK_SIGNAL_RECEIPT_FLAGS;
}

static void
peak_detach_controller_signal_receipt_add_flags(
    PeakDetachSignalReceiptReference reference,
    uint64_t flags)
{
    PeakDetachSignalReceipt* receipt = &signal_receipts[reference.index];
    uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
    while (peak_detach_controller_signal_receipt_tag(state) == reference.tag) {
        if (atomic_compare_exchange_strong_explicit(&receipt->state, &state,
                                                  state | flags,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            return;
        }
    }
}

static void
peak_detach_controller_signal_receipt_discard(
    PeakDetachSignalReceiptReference reference)
{
    PeakDetachSignalReceipt* receipt = &signal_receipts[reference.index];
    uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
    while (peak_detach_controller_signal_receipt_tag(state) == reference.tag) {
        if (atomic_compare_exchange_strong_explicit(&receipt->state, &state, 0,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            return;
        }
    }
}

static void
peak_detach_controller_signal_receipts_after_fork_child(void)
{
    if (signal_receipt_next_ticket == 1) {
        return;
    }
    /* Other parent threads and their queued packets do not survive fork. Keep
     * ticket/epoch counters monotonic, but do not inherit their receipt debt.
     * The inherited high-water bound remains conservative after clearing. */
    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        atomic_store_explicit(&signal_receipts[i].state, 0, memory_order_relaxed);
    }
}

static uint32_t
peak_detach_controller_signal_receipt_capacity(void)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    extern uint32_t peak_test_signal_receipt_capacity(void) __attribute__((weak));
    if (peak_test_signal_receipt_capacity != NULL) {
        uint32_t limit = peak_test_signal_receipt_capacity();
        if (limit < PEAK_DETACH_HELPER_MAX_THREADS) {
            return limit;
        }
    }
#endif
    return PEAK_DETACH_HELPER_MAX_THREADS;
}

static int
peak_detach_controller_signal_receipts_reap_exited(int filter_signum, int* pending)
{
#if defined(__linux__)
    int saved_errno = errno;
    int reaped = 0;
    pid_t tgid = (pid_t)peak_exec_raw_syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0);
    int active_epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    for (uint32_t i = 0; i < signal_receipt_high_water; i++) {
        PeakDetachSignalReceipt* receipt = &signal_receipts[i];
        uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
        if ((state & (PEAK_SIGNAL_RECEIPT_RETIRED | PEAK_SIGNAL_RECEIPT_SENT |
                      PEAK_SIGNAL_RECEIPT_SEEN)) !=
                (PEAK_SIGNAL_RECEIPT_RETIRED | PEAK_SIGNAL_RECEIPT_SENT)) {
            continue;
        }
        int epoch = atomic_load_explicit(&receipt->epoch, memory_order_relaxed);
        pid_t tid = (pid_t)atomic_load_explicit(&receipt->tid, memory_order_relaxed);
        int signum = atomic_load_explicit(&receipt->signum, memory_order_relaxed);
        if (filter_signum != 0 && signum != filter_signum) {
            continue;
        }
        if (tgid <= 0 || epoch <= 0 || epoch == active_epoch || tid <= 0) {
            if (pending != NULL) {
                *pending = 1;
                break;
            }
            continue;
        }
        /* For native Linux syscall semantics, ESRCH after a completed
         * thread-directed send proves its task can no longer receive it.
         * A later task cannot inherit that task's private pending queue;
         * same-group TID reuse before this probe yields success and is kept.
         * No queue or signal disposition is modified by this null probe. */
        long rc = peak_exec_raw_syscall6(SYS_tgkill, (long)tgid, (long)tid,
                                        0, 0, 0, 0);
        int probe_errno = errno;
        if (rc != -1 || probe_errno != ESRCH) {
            if (pending != NULL) {
                *pending = 1;
                break;
            }
            continue;
        }
        /* The mutation guard or migration mutex excludes allocation. Compare
         * the tagged state against a handler's concurrent SEEN update. */
        if (!atomic_compare_exchange_strong_explicit(&receipt->state, &state, 0,
                                                     memory_order_acq_rel,
                                                     memory_order_acquire)) {
            continue;
        }
        reaped++;
#ifdef PEAK_ENABLE_TEST_HOOKS
        extern void peak_test_signal_receipt_reaped(int, pid_t, int)
            __attribute__((weak));
        if (peak_test_signal_receipt_reaped != NULL) {
            int hook_errno = errno;
            peak_test_signal_receipt_reaped(epoch, tid, signum);
            errno = hook_errno;
        }
#endif
    }
    errno = saved_errno;
    return reaped;
#else
    (void)filter_signum;
    (void)pending;
    return 0;
#endif
}

int
peak_detach_controller_signal_migration_blocked(int signum)
{
    /* The migration mutex excludes new receipt publishers. Existing handlers
     * can still consume retired receipts while we check. */
    int pending = 0;
    if (signal_receipt_high_water != 0) {
        (void)peak_detach_controller_signal_receipts_reap_exited(signum, &pending);
    }
    return pending;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
int
peak_detach_controller_test_reap_exited_receipts(void)
{
    int saved_errno = errno;
    peak_detach_controller_lock_mutation_guard();
    int reaped = peak_detach_controller_signal_receipts_reap_exited(0, NULL);
    peak_detach_controller_unlock_mutation_guard();
    errno = saved_errno;
    return reaped;
}
#endif

static gboolean
peak_detach_controller_signal_receipt_reserve(
    int epoch,
    pid_t tid,
    int signum,
    PeakDetachSignalReceiptReference* reference,
    PeakDetachStatus* status_out)
{
    const char* failure_reason = "signal-receipt-capacity";
    /* Allocation tickets do not appear in the wire cookie. An unconsumed
     * identity must remain unique across the whole ledger, including records
     * beyond a free slot or the test-only allocation-capacity limit. Records
     * above the high-water bound have never been published and remain zero. */
    for (uint32_t i = 0; i < signal_receipt_high_water; i++) {
        PeakDetachSignalReceipt* receipt = &signal_receipts[i];
        uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
        if (state != 0 && (state & PEAK_SIGNAL_RECEIPT_SEEN) == 0 &&
            atomic_load_explicit(&receipt->epoch, memory_order_relaxed) == epoch &&
            atomic_load_explicit(&receipt->tid, memory_order_relaxed) == (int)tid &&
            atomic_load_explicit(&receipt->signum, memory_order_relaxed) == signum) {
            failure_reason = "signal-receipt-identity-pending";
            goto fail;
        }
    }
    uint32_t capacity = peak_detach_controller_signal_receipt_capacity();
    if (signal_receipt_next_ticket > (UINT64_MAX >> 4)) {
        failure_reason = "signal-receipt-ticket-exhausted";
        goto fail;
    }
    gboolean retried_capacity = FALSE;
retry_allocation:
    for (uint32_t i = 0; i < capacity; i++) {
        PeakDetachSignalReceipt* receipt = &signal_receipts[i];
        uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
        /* SEEN before sender return is not reclaimable: the sender still has
         * to publish SENT or discard its failed send with this same ticket. */
        if ((state & (PEAK_SIGNAL_RECEIPT_SENT | PEAK_SIGNAL_RECEIPT_SEEN)) ==
                (PEAK_SIGNAL_RECEIPT_SENT | PEAK_SIGNAL_RECEIPT_SEEN)) {
            (void)atomic_compare_exchange_strong_explicit(&receipt->state,
                                                         &state, 0,
                                                         memory_order_acq_rel,
                                                         memory_order_acquire);
            state = atomic_load_explicit(&receipt->state, memory_order_acquire);
        }
        if (state != 0) {
            continue;
        }
        uint64_t tag = signal_receipt_next_ticket++ << 4;
        atomic_store_explicit(&receipt->epoch, epoch, memory_order_relaxed);
        atomic_store_explicit(&receipt->tid, (int)tid, memory_order_relaxed);
        atomic_store_explicit(&receipt->signum, signum, memory_order_relaxed);
        if (signal_receipt_high_water < i + 1) {
            signal_receipt_high_water = i + 1;
        }
        atomic_store_explicit(&receipt->state,
                              tag | PEAK_SIGNAL_RECEIPT_PUBLISHED,
                              memory_order_release);
        reference->index = i;
        reference->tag = tag;
        return TRUE;
    }
    /* Healthy allocation performs no liveness probes. On capacity pressure,
     * reclaim only positively exited targets and retry this search once.
     * The earlier identity check remains valid: the mutation guard excludes
     * new publishers, and this sweep can only remove retired records. */
    if (!retried_capacity) {
        retried_capacity = TRUE;
        if (peak_detach_controller_signal_receipts_reap_exited(0, NULL) != 0) {
            goto retry_allocation;
        }
    }
fail:
    peak_detach_controller_note_failure_detail(failure_reason, (long)tid,
                                               (uintptr_t)signum,
                                               (uintptr_t)epoch);
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
    }
    return FALSE;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
/* Protocol-state simulation only: the controller already owns the mutation
 * guard. This creates no packet and makes no claim of actual TID reuse. */
int
peak_detach_controller_test_seed_pending_identity(
    int epoch, pid_t tid, int signum, gboolean sent,
    int* epoch_out, pid_t* tid_out, int* signum_out, uint64_t* state_out)
{
    uint32_t index = PEAK_DETACH_HELPER_MAX_THREADS - 1;
    PeakDetachSignalReceipt* receipt = &signal_receipts[index];
    if (atomic_load_explicit(&receipt->state, memory_order_acquire) != 0 ||
        signal_receipt_next_ticket > (UINT64_MAX >> 4)) {
        return -1;
    }
    uint64_t tag = signal_receipt_next_ticket++ << 4;
    atomic_store_explicit(&receipt->epoch, epoch, memory_order_relaxed);
    atomic_store_explicit(&receipt->tid, (int)tid, memory_order_relaxed);
    atomic_store_explicit(&receipt->signum, signum, memory_order_relaxed);
    if (signal_receipt_high_water < index + 1) {
        signal_receipt_high_water = index + 1;
    }
    atomic_store_explicit(&receipt->state,
                          tag | PEAK_SIGNAL_RECEIPT_PUBLISHED |
                              (sent ? PEAK_SIGNAL_RECEIPT_SENT : 0),
                          memory_order_release);
    *epoch_out = atomic_load_explicit(&receipt->epoch, memory_order_relaxed);
    *tid_out = (pid_t)atomic_load_explicit(&receipt->tid, memory_order_relaxed);
    *signum_out = atomic_load_explicit(&receipt->signum, memory_order_relaxed);
    *state_out = atomic_load_explicit(&receipt->state, memory_order_acquire);
    return (int)index;
}
#endif

static int
peak_detach_controller_signal_send_owned(
    pid_t tid,
    int signum,
    int epoch,
    PeakDetachSignalReceiptReference reference)
{
    int rc = peak_signal_policy_send_thread_signal(
        tid, signum, peak_signal_policy_cookie_for(epoch, tid));
    int saved_errno = errno;
    if (rc == 0) {
        peak_detach_controller_signal_receipt_add_flags(reference,
                                                        PEAK_SIGNAL_RECEIPT_SENT);
    } else {
        peak_detach_controller_signal_receipt_discard(reference);
    }
    errno = saved_errno;
    return rc;
}

static void
peak_detach_controller_signal_receipts_retire_epoch(int epoch)
{
    for (uint32_t i = 0; i < signal_receipt_high_water; i++) {
        PeakDetachSignalReceipt* receipt = &signal_receipts[i];
        uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
        uint64_t tag = peak_detach_controller_signal_receipt_tag(state);
        if (state == 0 || atomic_load_explicit(&receipt->epoch,
                                               memory_order_relaxed) != epoch) {
            continue;
        }
        while (peak_detach_controller_signal_receipt_tag(state) == tag) {
            uint64_t next = (state & PEAK_SIGNAL_RECEIPT_SENT) != 0
                ? state | PEAK_SIGNAL_RECEIPT_RETIRED : 0;
            if (atomic_compare_exchange_strong_explicit(&receipt->state, &state, next,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire)) {
                break;
            }
        }
    }
}

static gboolean
peak_detach_controller_signal_receipt_note_seen(int signum,
                                                pid_t tid,
                                                const siginfo_t* info,
                                                gboolean retired_only)
{
    for (uint32_t i = 0; i < PEAK_DETACH_HELPER_MAX_THREADS; i++) {
        PeakDetachSignalReceipt* receipt = &signal_receipts[i];
        uint64_t state = atomic_load_explicit(&receipt->state, memory_order_acquire);
        uint64_t tag = peak_detach_controller_signal_receipt_tag(state);
        int receipt_epoch = atomic_load_explicit(&receipt->epoch, memory_order_relaxed);
        if (state == 0 ||
            atomic_load_explicit(&receipt->tid, memory_order_relaxed) != (int)tid ||
            atomic_load_explicit(&receipt->signum, memory_order_relaxed) != signum ||
            !peak_signal_policy_cookie_matches_async(
                info, receipt_epoch, tid)) {
            continue;
        }
        while (peak_detach_controller_signal_receipt_tag(state) == tag) {
            if ((state & PEAK_SIGNAL_RECEIPT_SEEN) != 0 ||
                (retired_only &&
                 (state & (PEAK_SIGNAL_RECEIPT_SENT | PEAK_SIGNAL_RECEIPT_RETIRED)) !=
                     (PEAK_SIGNAL_RECEIPT_SENT | PEAK_SIGNAL_RECEIPT_RETIRED))) {
                break;
            }
            if (atomic_compare_exchange_strong_explicit(&receipt->state, &state,
                                                      state | PEAK_SIGNAL_RECEIPT_SEEN,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire)) {
                /* No access through receipt after claiming this allocation. */
#ifdef PEAK_ENABLE_TEST_HOOKS
                extern void peak_test_signal_retired_receipt_consumed(
                    int, int, pid_t, unsigned long) __attribute__((weak));
                if (retired_only && peak_test_signal_retired_receipt_consumed != NULL) {
                    int saved_errno = errno;
                    peak_test_signal_retired_receipt_consumed(
                        signum, receipt_epoch, tid,
                        (unsigned long)(uintptr_t)info->si_value.sival_ptr);
                    errno = saved_errno;
                }
#endif
                return TRUE;
            }
        }
    }
    return FALSE;
}

static void
peak_detach_controller_signal_handler(int signo, siginfo_t* info, void* context)
{
    int saved_errno = errno;
    int backend_signum =
        peak_detach_controller_signal_backend_signum_load();
    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    pid_t tid = (pid_t)peak_exec_raw_syscall6(SYS_gettid, 0, 0, 0, 0, 0, 0);
    if (signo != backend_signum || epoch == 0 ||
        !peak_signal_policy_cookie_matches_async(info, epoch, tid)) {
        /* A canceled generation is independent of current slots and may refer
         * to an old signal whose PEAK frame the kernel had already selected. */
        gboolean consumed = peak_detach_controller_signal_receipt_note_seen(
            signo, tid, info, TRUE);
        if (!consumed && signo == backend_signum) {
            peak_signal_policy_note_unexpected_delivery();
        }
        errno = saved_errno;
        return;
    }

    /* A current cookie acknowledges STOP only after claiming its receipt. */
    if (!peak_detach_controller_signal_receipt_note_seen(signo, tid, info, FALSE)) {
        peak_signal_policy_note_unexpected_delivery();
        errno = saved_errno;
        return;
    }
    PeakDetachSignalSlot* slot =
        peak_detach_controller_signal_pin_slot(tid, epoch);
    if (slot == NULL) {
        errno = saved_errno;
        return;
    }

    uintptr_t pc = 0;
    uint64_t saved_mask;
    memcpy(&saved_mask, &((ucontext_t*)context)->uc_sigmask, sizeof(saved_mask));
    atomic_store_explicit(&slot->evacuation_trap_blocked,
        (saved_mask & (UINT64_C(1) << (SIGTRAP - 1))) != 0,
        memory_order_relaxed);
    if (peak_detach_controller_signal_get_pc(context, &pc)) {
        atomic_store_explicit(&slot->pc, pc, memory_order_relaxed);
    } else {
        atomic_store_explicit(&slot->pc, 0, memory_order_relaxed);
    }
    peak_detach_controller_signal_publish_ack(&slot->arrived_epoch, epoch);

    (void)peak_detach_controller_signal_wait_for_release(slot,
                                                         epoch,
                                                         context,
                                                         TRUE);
    peak_detach_controller_signal_slot_unpin(slot);
    errno = saved_errno;
}

static void
peak_detach_controller_forward_unhandled_trap(int signo,
                                             siginfo_t* info,
                                             void* context)
{
    if (previous_trap_action.sa_handler == SIG_DFL ||
        previous_trap_action.sa_handler == NULL) {
        (void)sigaction(SIGTRAP, &previous_trap_action, NULL);
        pid_t tid =
            (pid_t)peak_exec_raw_syscall6(SYS_gettid, 0, 0, 0, 0, 0, 0);
        (void)peak_exec_raw_syscall6(SYS_tgkill,
                                     (long)getpid(),
                                     (long)tid,
                                     SIGTRAP,
                                     0,
                                     0,
                                     0);
        return;
    }

    /* Our trampoline's kernel action masks all signals. Before invoking an
     * application handler, reproduce the native action's signal mask, including
     * SA_NODEFER. The interrupted mask in ucontext remains unchanged. */
    uint64_t mask, action_mask, discarded;
    memcpy(&mask, &((ucontext_t*)context)->uc_sigmask, sizeof(mask));
    memcpy(&action_mask, &previous_trap_action.sa_mask, sizeof(action_mask));
    mask |= action_mask;
    if ((previous_trap_action.sa_flags & SA_NODEFER) == 0)
        mask |= UINT64_C(1) << (SIGTRAP - 1);
    if (peak_exec_raw_syscall6(SYS_rt_sigprocmask, SIG_SETMASK,
                              (long)(uintptr_t)&mask, (long)(uintptr_t)&discarded,
                              sizeof(mask), 0, 0) != 0)
        peak_detach_controller_mark_helper_fatal(
            "signal trap application mask restoration", PEAK_DETACH_STATUS_UNSUPPORTED);

    if ((previous_trap_action.sa_flags & SA_SIGINFO) != 0)
        previous_trap_action.sa_sigaction(signo, info, context);
    else
        previous_trap_action.sa_handler(signo);
}

static void
peak_detach_controller_signal_trap_handler(int signo, siginfo_t* info, void* context)
{
    int saved_errno = errno;
    if (signo != SIGTRAP) {
        return;
    }

    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    if (epoch == 0) {
        errno = saved_errno;
        peak_detach_controller_forward_unhandled_trap(signo, info, context);
        return;
    }

    pid_t tid = (pid_t)peak_exec_raw_syscall6(SYS_gettid, 0, 0, 0, 0, 0, 0);
    PeakDetachSignalSlot* slot =
        peak_detach_controller_signal_pin_slot(tid, epoch);
    if (slot == NULL ||
        atomic_load_explicit(&slot->evacuate_epoch, memory_order_acquire) != epoch) {
        if (slot != NULL) {
            peak_detach_controller_signal_slot_unpin(slot);
        }
        errno = saved_errno;
        peak_detach_controller_forward_unhandled_trap(signo, info, context);
        return;
    }

    uintptr_t pc = 0;
    uintptr_t breakpoint_pc =
        atomic_load_explicit(&slot->evacuate_breakpoint_pc, memory_order_acquire);
    if (info == NULL || (info->si_code != TRAP_BRKPT && info->si_code != SI_KERNEL) ||
        !peak_detach_controller_signal_get_pc(context, &pc) ||
        !peak_detach_controller_signal_breakpoint_pc_matches(pc, breakpoint_pc) ||
        !peak_detach_controller_signal_set_pc(context, breakpoint_pc)) {
        atomic_store_explicit(&slot->evacuate_status, -1, memory_order_release);
        /* Wait until the controller restores the temporary instruction and
         * releases the transaction before forwarding the unrelated trap. */
        memcpy(&((ucontext_t*)context)->uc_sigmask, &slot->pre_evacuation_mask,
               sizeof(slot->pre_evacuation_mask));
        (void)peak_detach_controller_signal_wait_for_release(slot, epoch, context, FALSE);
        peak_detach_controller_signal_slot_unpin(slot);
        errno = saved_errno;
        peak_detach_controller_forward_unhandled_trap(signo, info, context);
        return;
    }

    atomic_store_explicit(&slot->pc, breakpoint_pc, memory_order_release);
    atomic_store_explicit(&slot->evacuate_status, 1, memory_order_release);
    atomic_store_explicit(&slot->evacuated_epoch, epoch, memory_order_release);
    memcpy(&((ucontext_t*)context)->uc_sigmask, &slot->pre_evacuation_mask,
           sizeof(slot->pre_evacuation_mask));
    (void)peak_detach_controller_signal_wait_for_release(slot,
                                                         epoch,
                                                         context,
                                                         FALSE);
    peak_detach_controller_signal_slot_unpin(slot);
    errno = saved_errno;
}

static gboolean
peak_detach_controller_install_signal_backend_handler(int candidate);

static gboolean
peak_detach_controller_install_signal_trap_handler(int candidate);

static void
peak_detach_controller_init_signal_backend_once(void)
{
    if (!peak_detach_controller_signal_backend_supported()) {
        peak_detach_controller_signal_backend_signum_store(0);
        return;
    }

    int candidate = peak_signal_policy_choose_reserved_signal();
    if (candidate <= 0 || candidate > SIGRTMAX) {
        peak_detach_controller_signal_backend_signum_store(0);
        return;
    }

    if (!peak_detach_controller_install_signal_backend_handler(candidate)) {
        peak_signal_policy_clear_reserved_signal();
        peak_detach_controller_signal_backend_signum_store(0);
        return;
    }
    (void)peak_detach_controller_install_signal_trap_handler(candidate);

    peak_detach_controller_signal_backend_signum_store(candidate);
}

static gboolean
peak_detach_controller_install_signal_backend_handler(int candidate)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    /* A published arrived slot must stay parked. Include libc's hidden
     * cancellation signals as well as ordinary application handlers. */
    memset(&action.sa_mask, 0xff, sizeof(action.sa_mask));
    action.sa_sigaction = peak_detach_controller_signal_handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    peak_signal_policy_enter_internal();
    int install_rc = sigaction(candidate, &action, NULL);
    peak_signal_policy_leave_internal();
    if (install_rc != 0) {
        return FALSE;
    }
    (void)peak_signal_policy_unblock_reserved_for_current_thread();
    return TRUE;
}

static gboolean
peak_detach_controller_install_signal_trap_handler(int candidate)
{
    (void)candidate;
    signal_breakpoint_supported = FALSE;
    /* A signal migration may refresh the trap mask, but the application
     * can replace our SIGTRAP handler between mutation transactions. */
    if (signal_trap_handler_installed &&
        !peak_detach_controller_signal_trap_handler_is_installed()) {
        return FALSE;
    }
    if (!signal_trap_handler_installed) {
        /* Probe the same kernel operation and argument shape used to restore
         * the application handler's execution mask. */
        uint64_t mask, discarded;
        if (peak_exec_raw_syscall6(SYS_rt_sigprocmask, SIG_SETMASK, 0,
                                   (long)(uintptr_t)&mask, sizeof(mask), 0, 0) != 0 ||
            peak_exec_raw_syscall6(SYS_rt_sigprocmask, SIG_SETMASK,
                                   (long)(uintptr_t)&mask, (long)(uintptr_t)&discarded,
                                   sizeof(mask), 0, 0) != 0)
            return FALSE;
        memset(&previous_trap_action, 0, sizeof(previous_trap_action));
        peak_signal_policy_enter_internal();
        int trap_query_rc = sigaction(SIGTRAP, NULL, &previous_trap_action);
        peak_signal_policy_leave_internal();
        /* The kernel must reset one-shot actions on delivery. Catching an
         * ignored signal would also make it capable of interrupting a syscall.
         * Keep ordinary STOP available with either native disposition. */
        if (trap_query_rc != 0 || previous_trap_action.sa_handler == SIG_IGN ||
            (previous_trap_action.sa_flags & SA_RESETHAND) != 0)
            return FALSE;
    }

    struct sigaction trap_action;
    memset(&trap_action, 0, sizeof(trap_action));
    memset(&trap_action.sa_mask, 0xff, sizeof(trap_action.sa_mask));
    trap_action.sa_sigaction = peak_detach_controller_signal_trap_handler;
    trap_action.sa_flags = SA_SIGINFO |
        (previous_trap_action.sa_flags & (SA_ONSTACK | SA_RESTART));
    peak_signal_policy_enter_internal();
    int trap_install_rc = sigaction(SIGTRAP, &trap_action, NULL);
    peak_signal_policy_leave_internal();
    if (trap_install_rc == 0) {
        signal_trap_handler_installed = 1;
        signal_breakpoint_supported =
            peak_detach_controller_signal_breakpoint_arch_supported();
        return TRUE;
    }

    return FALSE;
}

static gboolean
peak_detach_controller_ensure_signal_backend(PeakDetachStatus* status_out)
{
    (void)pthread_once(&signal_backend_initialized,
                       peak_detach_controller_init_signal_backend_once);
    int backend_signum =
        peak_detach_controller_signal_backend_signum_load();
    if (backend_signum == 0) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }

    int reserved_signum = peak_signal_policy_reserved_signal();
    if (reserved_signum <= 0 || reserved_signum > SIGRTMAX) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }
    gboolean protective;
    gboolean handler_installed =
        peak_detach_controller_signal_handler_is_installed(reserved_signum, &protective);
    /* A migration can return to the cached signal number. The protective
     * handler identifies a PEAK reservation that still needs our handler. */
    if (protective &&
        peak_detach_controller_install_signal_backend_handler(reserved_signum)) {
        (void)peak_detach_controller_install_signal_trap_handler(reserved_signum);
        peak_detach_controller_signal_backend_signum_store(reserved_signum);
        backend_signum = reserved_signum;
        handler_installed =
            peak_detach_controller_signal_handler_is_installed(reserved_signum, NULL);
    }
    int unexpected_deliveries =
        peak_signal_policy_unexpected_delivery_count();
    if (!handler_installed || reserved_signum != backend_signum || unexpected_deliveries != 0) {
        peak_detach_controller_note_failure_detail(
            unexpected_deliveries != 0 ? "signal-unexpected-delivery" :
                                         "signal-handler-not-installed",
            0,
            (uintptr_t)backend_signum,
            unexpected_deliveries > 0 ? (uintptr_t)unexpected_deliveries : 0);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }
    if (!peak_detach_controller_thread_creation_gate_installed()) {
        if (!warned_signal_gate_unavailable) {
            warned_signal_gate_unavailable = TRUE;
            g_printerr("[peak] strict signal detach requested, but pthread_create interception is not installed; refusing signal-backed physical mutation\n");
        }
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static gboolean
peak_detach_controller_signal_slot_active(const PeakDetachSignalSlot* slot,
                                          int epoch)
{
    return (atomic_load_explicit(&slot->lifetime, memory_order_acquire) & PEAK_SIGNAL_SLOT_OPEN) != 0 &&
           atomic_load_explicit(&slot->active_epoch, memory_order_acquire) == epoch;
}

static void
peak_detach_controller_signal_clear_slots(void)
{
    uint32_t count = atomic_load_explicit(&signal_slot_count, memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        peak_detach_controller_signal_slot_close(peak_detach_controller_current_slot_at(i));
    }
    atomic_store_explicit(&signal_slot_count, 0, memory_order_release);
    atomic_store_explicit(&signal_hold_epoch, 0, memory_order_release);
    atomic_store_explicit(&signal_release_epoch, 0, memory_order_release);
    peak_detach_controller_signal_wake_release_waiters();
}

static void
peak_detach_controller_signal_deactivate_exited_slots(int epoch)
{
    pid_t pid = getpid();

    for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
        PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        if (!peak_detach_controller_signal_slot_active(slot, epoch) ||
            atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) == epoch) {
            continue;
        }
        if (syscall(SYS_tgkill, pid, atomic_load_explicit(&slot->tid, memory_order_acquire), 0) != 0 && errno == ESRCH) {
            peak_detach_controller_signal_slot_close(slot);
        }
    }
}

static gboolean
peak_detach_controller_signal_tid_is_active(pid_t tid, int epoch)
{
    for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
        const PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        if (atomic_load_explicit(&slot->tid, memory_order_acquire) == (int)tid &&
            peak_detach_controller_signal_slot_active(slot, epoch) &&
            atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) == epoch) {
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean
peak_detach_controller_signal_admit_thread(pid_t tid,
                                           int epoch,
                                           double deadline,
                                           PeakDetachStatus* status_out)
{
    PeakDetachSignalSlot* slot =
        peak_detach_controller_signal_alloc_slot(tid, epoch);

    if (slot == NULL) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }

    if (atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) == epoch) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_SAFE;
        }
        return TRUE;
    }

    int backend_signum =
        peak_detach_controller_signal_backend_signum_load();
    int blocked = peak_detach_controller_signal_tid_blocks_reserved(tid);
    if (blocked != 0) {
        peak_detach_controller_note_failure_detail(
            blocked > 0 ? "signal-reserved-blocked" :
                          "signal-reserved-mask-unknown",
            (long)tid,
            (uintptr_t)backend_signum,
            (uintptr_t)epoch);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }

    PeakDetachSignalReceiptReference receipt;
    if (!peak_detach_controller_signal_receipt_reserve(epoch, tid, backend_signum,
                                                       &receipt, status_out)) {
        return FALSE;
    }
    if (peak_detach_controller_signal_send_owned(tid, backend_signum, epoch,
                                                receipt) != 0) {
        if (errno == ESRCH) {
            peak_detach_controller_signal_slot_close(slot);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_SAFE;
            }
            return TRUE;
        }
        peak_detach_controller_signal_release_or_fatal("signal admit send failure");
        if (status_out != NULL) {
            *status_out = errno == EAGAIN ? PEAK_DETACH_STATUS_TIMEOUT :
                          peak_detach_controller_errno_status();
        }
        return FALSE;
    }

    for (;;) {
        if (atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) == epoch) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_SAFE;
            }
            return TRUE;
        }
        if (syscall(SYS_tgkill, getpid(), tid, 0) != 0 && errno == ESRCH) {
            peak_detach_controller_signal_slot_close(slot);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_SAFE;
            }
            return TRUE;
        }
        if (peak_detach_controller_monotonic_second() >= deadline) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_TIMEOUT;
            }
            return FALSE;
        }
        peak_detach_controller_signal_wait_ack(&slot->arrived_epoch);
    }
}

typedef struct {
    uint64_t inode;
    int64_t offset;
    uint16_t record_length;
    uint8_t type;
    char name[];
} PeakProcDirent;

_Static_assert(offsetof(PeakProcDirent, record_length) == 16 &&
               offsetof(PeakProcDirent, name) == 19, "Linux getdents64 ABI");

typedef struct {
    unsigned char buffer[4096];
    size_t used;
    size_t next;
} PeakProcTaskReader;

/* Return 1 for a TID, 0 at end of file, and -1 on malformed input or I/O error. */
static int
peak_detach_controller_next_proc_tid(int fd, PeakProcTaskReader* reader, pid_t* tid)
{
    for (;;) {
        if (reader->next == reader->used) {
            long count = peak_detach_controller_read_proc(SYS_getdents64, fd,
                reader->buffer, sizeof(reader->buffer));
            if (count <= 0)
                return (int)count;
            reader->next = 0;
            reader->used = (size_t)count;
        }

        size_t remaining = reader->used - reader->next;
        const size_t name_offset = offsetof(PeakProcDirent, name);
        if (remaining <= name_offset)
            return -1;
        const unsigned char* record = reader->buffer + reader->next;
        uint16_t length;
        memcpy(&length, record + offsetof(PeakProcDirent, record_length), sizeof(length));
        if (length <= name_offset || length > remaining)
            return -1;
        reader->next += length;
        const char* name = (const char*)record + name_offset;
        const char* end = memchr(name, '\0', length - name_offset);
        if (end == NULL)
            return -1;
        if ((end - name == 1 && name[0] == '.') ||
            (end - name == 2 && name[0] == '.' && name[1] == '.'))
            continue;

        int value = 0;
        for (; name < end; name++) {
            int digit = *name - '0';
            if (digit < 0 || digit > 9 || value > (INT_MAX - digit) / 10)
                return -1;
            value = value * 10 + digit;
        }
        if (value == 0)
            return -1;
        *tid = (pid_t)value;
        return 1;
    }
}

static gboolean
peak_detach_controller_signal_verify_no_unheld_threads(pid_t controller_tid,
                                                       int epoch,
                                                       gboolean allow_admit,
                                                       gboolean require_gate_waiter,
                                                       const char* failure_reason,
                                                       double deadline,
                                                       PeakDetachStatus* status_out)
{
    for (;;) {
        gboolean admitted = FALSE;
        gboolean waiting_for_gate = FALSE;
        pid_t waiting_tid = 0;
        int gate_epoch = atomic_load_explicit(&strict_mutation_thread_gate,
                                              memory_order_acquire);
        int fd = peak_detach_controller_open_proc("/proc/self/task", O_DIRECTORY);
        if (fd < 0) {
            if (status_out != NULL)
                *status_out = peak_detach_controller_errno_status();
            return FALSE;
        }

        PeakProcTaskReader reader;
        reader.used = reader.next = 0;
        pid_t tid = 0;
        int result;
        while ((result = peak_detach_controller_next_proc_tid(fd, &reader, &tid)) > 0) {
            if (tid == controller_tid) {
                continue;
            }
            if (peak_detach_controller_signal_tid_is_active(tid, epoch)) {
                continue;
            }
            if (!allow_admit) {
                peak_detach_controller_note_failure_detail(
                    failure_reason != NULL ? failure_reason :
                                             "signal-unheld-thread",
                    (long)tid,
                    0,
                    (uintptr_t)epoch);
                (void)peak_exec_raw_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                }
                return FALSE;
            }
            if (require_gate_waiter &&
                !peak_detach_controller_thread_is_gate_waiter(tid, gate_epoch)) {
                waiting_for_gate = TRUE;
                waiting_tid = tid;
                continue;
            }
            if (!peak_detach_controller_signal_admit_thread(tid,
                                                            epoch,
                                                            deadline,
                                                            status_out)) {
                (void)peak_exec_raw_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
                return FALSE;
            }
            admitted = TRUE;
        }

        (void)peak_exec_raw_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
        if (result < 0) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }
        if (!admitted && !waiting_for_gate) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_SAFE;
            }
            return TRUE;
        }
        if (peak_detach_controller_monotonic_second() >= deadline) {
            if (waiting_for_gate) {
                peak_detach_controller_note_failure_detail(
                    failure_reason != NULL ? failure_reason :
                                             "signal-unheld-not-gated",
                    (long)waiting_tid,
                    0,
                    (uintptr_t)gate_epoch);
            }
            if (status_out != NULL) {
                *status_out = waiting_for_gate ?
                    PEAK_DETACH_STATUS_CLASSIFY_FAILED :
                    PEAK_DETACH_STATUS_TIMEOUT;
            }
            return FALSE;
        }
        usleep(1000);
    }
}

static gboolean
peak_detach_controller_signal_release(PeakDetachStatus* status_out)
{
    (void)peak_detach_controller_signal_check_contamination(status_out);
    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    if (epoch == 0) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_SAFE;
        }
        return TRUE;
    }

    /* Preserve successfully sent identities before this generation can lose
     * its active hold. Never-sent reservations do not create ownership credit. */
    peak_detach_controller_signal_receipts_retire_epoch(epoch);

    /* Mutation/rollback is complete. Open before handlers can run nested user
     * handlers while we wait for their release acknowledgements. */
    peak_filesystem_stat_guard_resume();
    atomic_store_explicit(&signal_release_epoch, epoch, memory_order_release);
    peak_detach_controller_signal_wake_release_waiters();

    double deadline = peak_detach_controller_monotonic_second() +
        ((double)PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS / 1000.0);
    for (;;) {
        _Atomic int* pending = NULL;
        for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
            PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
            if (peak_detach_controller_signal_slot_active(slot, epoch) &&
                atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) == epoch &&
                atomic_load_explicit(&slot->done_epoch, memory_order_acquire) != epoch) {
                pending = &slot->done_epoch;
                break;
            }
        }
        if (pending == NULL) {
            gboolean rewrite_ok = TRUE;
            for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
                PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
                if (!peak_detach_controller_signal_slot_active(slot, epoch)) {
                    continue;
                }
                if (atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) != epoch) {
                    break;
                }
                if (atomic_load_explicit(&slot->rewrite_epoch, memory_order_acquire) == epoch &&
                    atomic_load_explicit(&slot->rewrite_status, memory_order_acquire) != 1) {
                    rewrite_ok = FALSE;
                    break;
                }
            }
            /* Close admission before hiding the map. Pinned old frames may
             * finish on their retained physical slots after cancellation. */
            peak_detach_controller_signal_clear_slots();
            if (!rewrite_ok) {
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_ERROR;
                }
                return FALSE;
            }
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_SAFE;
            }
            return TRUE;
        }
        if (peak_detach_controller_monotonic_second() >= deadline) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_TIMEOUT;
            }
            return FALSE;
        }
        peak_detach_controller_signal_wait_ack(pending);
    }
}

#ifdef PEAK_ENABLE_TEST_HOOKS
extern void peak_test_before_signal_forward_effect(void) __attribute__((weak));
extern void peak_test_after_signal_forward_effect(int action) __attribute__((weak));
#endif

static void
peak_detach_controller_signal_begin_forward_effect(void)
{
    signal_forward_effect_started = TRUE;
#ifdef PEAK_ENABLE_TEST_HOOKS
    if (peak_test_before_signal_forward_effect != NULL)
        peak_test_before_signal_forward_effect();
#endif
}

static void
peak_detach_controller_signal_observe_forward_effect(int action)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    if (peak_test_after_signal_forward_effect != NULL)
        peak_test_after_signal_forward_effect(action);
#else
    (void)action;
#endif
    (void)peak_detach_controller_signal_check_contamination(NULL);
}

static gboolean
peak_detach_controller_signal_check_contamination(PeakDetachStatus *status_out)
{
    if (peak_signal_policy_unexpected_delivery_count() == 0)
        return TRUE;
    if (signal_forward_effect_started)
        peak_detach_controller_mark_helper_fatal(
            "signal contamination after forward effect", PEAK_DETACH_STATUS_UNSUPPORTED);
    if (status_out != NULL)
        *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
    return FALSE;
}

static void
peak_detach_controller_signal_release_or_fatal(const char* context)
{
    PeakDetachStatus release_status = PEAK_DETACH_STATUS_ERROR;

    (void)peak_detach_controller_signal_check_contamination(&release_status);
    if (!peak_detach_controller_signal_release(&release_status)) {
        peak_detach_controller_mark_helper_fatal(context, release_status);
    }
}

static gboolean
peak_detach_controller_signal_stop_threads_impl(PeakDetachHelperThreadSnapshot* snapshots,
                                           uint32_t* snapshot_count_out,
                                           PeakDetachStatus* status_out)
{
    /* A fresh controller transaction only; never reset at release, which must
     * still diagnose contamination after permission or any evacuation effect. */
    signal_forward_effect_started = FALSE;
    if (!peak_detach_controller_ensure_signal_backend(status_out)) {
        return FALSE;
    }
    int backend_signum =
        peak_detach_controller_signal_backend_signum_load();

    pid_t controller_tid = (pid_t)syscall(SYS_gettid);
    int epoch = atomic_load_explicit(&signal_epoch_counter, memory_order_acquire);
    if (epoch <= 0 || epoch >= INT_MAX) {
        peak_detach_controller_note_failure_detail("signal-epoch-exhausted", 0,
                                                   (uintptr_t)backend_signum, 0);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }
    atomic_store_explicit(&signal_epoch_counter, epoch + 1, memory_order_release);

    peak_detach_controller_signal_clear_slots();
    atomic_store_explicit(&signal_hold_epoch, epoch, memory_order_release);
    *snapshot_count_out = 0;

    DIR* dir = opendir("/proc/self/task");
    if (dir == NULL) {
        peak_detach_controller_signal_clear_slots();
        if (status_out != NULL) {
            *status_out = peak_detach_controller_errno_status();
        }
        return FALSE;
    }

    for (;;) {
        errno = 0;
        struct dirent* entry = readdir(dir);
        if (entry == NULL) {
            break;
        }
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }
        char* end = NULL;
        long value = strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || value <= 0) {
            continue;
        }
        pid_t tid = (pid_t)value;
        if (tid == controller_tid) {
            continue;
        }
        PeakDetachSignalSlot* slot =
            peak_detach_controller_signal_alloc_slot(tid, epoch);
        if (slot == NULL) {
            closedir(dir);
            peak_detach_controller_signal_clear_slots();
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
            }
            return FALSE;
        }
    }

    gboolean enum_ok = errno == 0;
    closedir(dir);
    if (!enum_ok) {
        peak_detach_controller_signal_clear_slots();
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
        PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        if (!peak_detach_controller_signal_slot_active(slot, epoch)) {
            continue;
        }
        pid_t tid =
            (pid_t)atomic_load_explicit(&slot->tid, memory_order_acquire);
        int blocked = peak_detach_controller_signal_tid_blocks_reserved(tid);
        if (blocked != 0) {
            peak_detach_controller_note_failure_detail(
                blocked > 0 ? "signal-reserved-blocked" :
                              "signal-reserved-mask-unknown",
                (long)tid,
                (uintptr_t)backend_signum,
                (uintptr_t)epoch);
            peak_detach_controller_signal_clear_slots();
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
            }
            return FALSE;
        }
    }

#ifdef PEAK_ENABLE_TEST_HOOKS
    extern void peak_test_after_signal_mask_preflight(int) __attribute__((weak));
    if (peak_test_after_signal_mask_preflight != NULL) {
        int saved_errno = errno;
        peak_test_after_signal_mask_preflight(epoch);
        errno = saved_errno;
    }
#endif

    PeakDetachSignalReceiptReference* receipts = signal_initial_receipts;
    uint32_t count = atomic_load_explicit(&signal_slot_count, memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        receipts[i].tag = 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!peak_detach_controller_signal_slot_active(
                peak_detach_controller_current_slot_at(i), epoch)) {
            continue;
        }
        pid_t tid = (pid_t)atomic_load_explicit(&peak_detach_controller_current_slot_at(i)->tid,
                                               memory_order_acquire);
        if (!peak_detach_controller_signal_receipt_reserve(
                epoch, tid, backend_signum, &receipts[i], status_out)) {
            for (uint32_t j = 0; j < count; j++) {
                if (receipts[j].tag != 0) {
                    peak_detach_controller_signal_receipt_discard(receipts[j]);
                }
            }
            peak_detach_controller_signal_clear_slots();
            return FALSE;
        }
    }
    /* Mask inspection can run concurrently with an unexpected delivery. No
     * owned stop packet has been sent yet, so this failure discards unsent
     * reservations and clears slots. */
    int unexpected_deliveries = peak_signal_policy_unexpected_delivery_count();
    if (unexpected_deliveries != 0) {
        for (uint32_t i = 0; i < count; i++) {
            if (receipts[i].tag != 0) {
                peak_detach_controller_signal_receipt_discard(receipts[i]);
            }
        }
        peak_detach_controller_signal_clear_slots();
        peak_detach_controller_note_failure_detail(
            "signal-unexpected-delivery",
            0,
            (uintptr_t)backend_signum,
            unexpected_deliveries > 0 ? (uintptr_t)unexpected_deliveries : 0);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        }
        return FALSE;
    }

    for (uint32_t i = 0; i < count; i++) {
        PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        if (!peak_detach_controller_signal_slot_active(slot, epoch)) {
            continue;
        }
        pid_t tid =
            (pid_t)atomic_load_explicit(&slot->tid, memory_order_acquire);
        if (peak_detach_controller_signal_send_owned(tid, backend_signum, epoch,
                                                    receipts[i]) != 0) {
            if (errno == ESRCH) {
                peak_detach_controller_signal_slot_close(slot);
                continue;
            }
            peak_detach_controller_signal_release_or_fatal("signal stop send failure");
            if (status_out != NULL) {
                *status_out = errno == EAGAIN ? PEAK_DETACH_STATUS_TIMEOUT :
                              peak_detach_controller_errno_status();
            }
            return FALSE;
        }
    }

    double deadline = peak_detach_controller_monotonic_second() +
        ((double)PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS / 1000.0);
    for (;;) {
        _Atomic int* pending = NULL;
        peak_detach_controller_signal_deactivate_exited_slots(epoch);
        for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
            PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
            if (peak_detach_controller_signal_slot_active(slot, epoch) &&
                atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) != epoch) {
                pending = &slot->arrived_epoch;
                break;
            }
        }
        if (pending == NULL) {
            break;
        }
        if (peak_detach_controller_monotonic_second() >= deadline) {
            peak_detach_controller_signal_release_or_fatal("signal stop timeout");
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_TIMEOUT;
            }
            return FALSE;
        }
        peak_detach_controller_signal_wait_ack(pending);
    }

    if (!peak_detach_controller_signal_verify_no_unheld_threads(controller_tid,
                                                               epoch,
                                                               TRUE,
                                                               FALSE,
                                                               "signal-unheld-stop",
                                                               deadline,
                                                               status_out)) {
        peak_detach_controller_signal_release_or_fatal("signal stop verification failure");
        return FALSE;
    }

    for (uint32_t i = 0, count = atomic_load_explicit(&signal_slot_count, memory_order_acquire); i < count; i++) {
        PeakDetachSignalSlot* slot = peak_detach_controller_current_slot_at(i);
        if (!peak_detach_controller_signal_slot_active(slot, epoch) ||
            atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) != epoch) {
            continue;
        }
        if (*snapshot_count_out >= PEAK_DETACH_HELPER_MAX_THREADS) {
            peak_detach_controller_signal_release_or_fatal("signal stop snapshot overflow");
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
            }
            return FALSE;
        }
        PeakDetachHelperThreadSnapshot* snapshot =
            &snapshots[(*snapshot_count_out)++];
        snapshot->tid = atomic_load_explicit(&slot->tid, memory_order_acquire);
        snapshot->status = PEAK_DETACH_HELPER_THREAD_OK;
        snapshot->pc = (uint64_t)atomic_load_explicit(&slot->pc,
                                                       memory_order_acquire);
    }

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static gboolean
peak_detach_controller_signal_stop_threads(PeakDetachHelperThreadSnapshot* snapshots,
                                           uint32_t* snapshot_count_out,
                                           PeakDetachStatus* status_out)
{
    if (!peak_filesystem_stat_guard_try_stop()) {
        if (status_out != NULL) *status_out = PEAK_DETACH_STATUS_FILESYSTEM_STAT_BUSY;
        return FALSE;
    }
    gboolean ok = peak_detach_controller_signal_stop_threads_impl(snapshots, snapshot_count_out, status_out);
    if (!ok) peak_filesystem_stat_guard_resume();
    return ok;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
/* Exercise the real STOP/release protocol without installing an unrelated Gum
 * hook. The fixture creates all peers before this transaction. */
gboolean
peak_detach_controller_test_signal_window(
    gboolean (*body)(const PeakDetachHelperThreadSnapshot*, uint32_t, void*),
    void* data)
{
    PeakDetachHelperThreadSnapshot snapshots[PEAK_DETACH_HELPER_MAX_THREADS];
    uint32_t count = 0;
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    peak_detach_controller_lock_mutation_guard();
    peak_detach_controller_begin_thread_creation_gate();
    gboolean ok = peak_detach_controller_signal_stop_threads(snapshots, &count, &status);
    if (ok) {
        ok = body(snapshots, count, data);
        peak_detach_controller_signal_release_or_fatal("test signal window release");
    }
    peak_detach_controller_end_thread_creation_gate();
    peak_detach_controller_unlock_mutation_guard();
    return ok;
}
#endif

static int
peak_detach_controller_signal_write_with_mprotect(uint64_t address,
                                                   const uint8_t* bytes,
                                                   size_t size)
{
    long page_size_long = sysconf(_SC_PAGESIZE);
    if (page_size_long <= 0) {
        errno = EINVAL;
        return -1;
    }
    uintptr_t page_size = (uintptr_t)page_size_long;
    uintptr_t start = (uintptr_t)address & ~(page_size - 1u);
    if (UINTPTR_MAX - (uintptr_t)address < size + page_size - 1u) {
        errno = EINVAL;
        return -1;
    }
    uintptr_t finish = ((uintptr_t)address + size + page_size - 1u) &
        ~(page_size - 1u);
    if (finish <= start) {
        errno = EINVAL;
        return -1;
    }
    size_t protect_size = (size_t)(finish - start);
    if (mprotect((void*)start, protect_size, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return -1;
    memcpy((void*)(uintptr_t)address, bytes, size);
    __builtin___clear_cache((char*)(uintptr_t)address,
                            (char*)((uintptr_t)address + size));
    if (mprotect((void*)start, protect_size, PROT_READ | PROT_EXEC) != 0)
        peak_detach_controller_mark_helper_fatal("signal patch restore",
                                                PEAK_DETACH_STATUS_ERROR);
    return 0;
}

static int
peak_detach_controller_signal_write_memory_impl(uint64_t address,
                                                const uint8_t* bytes,
                                                size_t size, gboolean use_proc,
                                                long* proc_result)
{
    if (address == 0 || bytes == NULL || size == 0 ||
        size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
        address > UINTPTR_MAX || size > UINTPTR_MAX - (uintptr_t)address) {
        errno = EINVAL;
        return -1;
    }

    /* Preserve the private text VMA: toggling page protections can permanently
     * split the mapping after copy-on-write. No descriptor survives a write. */
    long written = -1;
#ifdef SYS_pwrite64
    if (use_proc) {
        long fd = peak_exec_raw_syscall6(SYS_openat, AT_FDCWD,
            (long)"/proc/self/mem", O_WRONLY | O_CLOEXEC, 0, 0, 0);
        if (fd >= 0) {
            written = peak_exec_raw_syscall6(SYS_pwrite64, fd, (long)bytes,
                                             size, address, 0, 0);
            (void)peak_exec_raw_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
        }
    }
#else
    (void)use_proc;
#endif
    if (proc_result != NULL)
        *proc_result = written;
    if (written <= 0) {
        /* Procfs can be unavailable or reject forced writes. Fall back only
         * before any part of the instruction has been written. */
        if (peak_detach_controller_signal_write_with_mprotect(address, bytes, size) != 0)
            return -1;
    } else {
        if ((size_t)written != size)
            peak_detach_controller_mark_helper_fatal("short signal patch",
                                                    PEAK_DETACH_STATUS_ERROR);
        __builtin___clear_cache((char*)(uintptr_t)address,
                                (char*)((uintptr_t)address + size));
    }
#ifdef PEAK_ENABLE_TEST_HOOKS
    extern int peak_test_after_signal_memory_write(uint64_t address, size_t size)
        __attribute__((weak));
    if (peak_test_after_signal_memory_write != NULL) {
        int injected_errno = peak_test_after_signal_memory_write(address, size);
        if (injected_errno != 0) {
            errno = injected_errno;
            return -1;
        }
    }
#endif
    if (memcmp((void*)(uintptr_t)address, bytes, size) != 0)
        peak_detach_controller_mark_helper_fatal("signal patch verification",
                                                PEAK_DETACH_STATUS_ERROR);
    return 0;
}

static int
peak_detach_controller_signal_write_memory(uint64_t address,
                                           const uint8_t* bytes, size_t size)
{
    return peak_detach_controller_signal_write_memory_impl(address, bytes, size,
                                                            TRUE, NULL);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
int
peak_detach_controller_test_signal_write_memory(uint64_t address,
                                                const uint8_t* bytes,
                                                size_t size, int force_fallback,
                                                long* proc_result)
{
    return peak_detach_controller_signal_write_memory_impl(address, bytes, size,
                                                            !force_fallback, proc_result);
}
#endif

static gboolean
peak_detach_controller_signal_temp_breakpoint_out_of_range(
    const PeakDetachHelperInstruction* instruction,
    int epoch,
    PeakDetachStatus* status_out)
{
    PeakDetachSignalSlot* slot =
        peak_detach_controller_signal_find_slot((pid_t)instruction->tid, epoch);
    uint64_t breakpoint_u64 = instruction->address + instruction->size;
    uintptr_t breakpoint_pc = (uintptr_t)breakpoint_u64;
    uint8_t original[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];
    uint8_t trap[PEAK_DETACH_HELPER_MAX_PATCH_BYTES];
    uint32_t trap_size = 0;

    if (!signal_breakpoint_supported ||
        !peak_detach_controller_signal_trap_handler_is_installed() ||
        slot == NULL ||
        atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) != epoch ||
        instruction->address == 0 || instruction->size == 0 ||
        instruction->size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
        breakpoint_u64 < instruction->address ||
        !peak_detach_controller_signal_breakpoint_bytes(trap, &trap_size) ||
        trap_size == 0 || trap_size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

#if defined(__aarch64__)
    if ((breakpoint_pc & 3u) != 0) {
        peak_detach_controller_note_failure_detail(
            "signal-breakpoint-unaligned",
            instruction != NULL ? (long)instruction->tid : 0,
            breakpoint_pc,
            instruction != NULL ? (uintptr_t)instruction->size : 0);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
        }
        return FALSE;
    }
#endif

    uintptr_t pc = atomic_load_explicit(&slot->pc, memory_order_acquire);
    if (!peak_detach_controller_signal_instruction_range_contains(
            instruction->address, instruction->size, pc)) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_SAFE;
        }
        return TRUE;
    }

    /* Never unblock an originally masked SIGTRAP to run the suffix. An
     * already-pending application trap could otherwise be selected first. */
    if (atomic_load_explicit(&slot->evacuation_trap_blocked, memory_order_acquire)) {
        peak_detach_controller_note_failure_detail(
            "signal-evac-trap-blocked", (long)instruction->tid, pc, instruction->size);
        if (status_out != NULL)
            *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
        return FALSE;
    }
    if (!peak_detach_controller_signal_check_contamination(status_out))
        return FALSE;
    const gboolean previous_effect = signal_forward_effect_started;
    peak_detach_controller_signal_begin_forward_effect();
    (void)peak_detach_controller_signal_check_contamination(status_out);
    memcpy(original, (void*)breakpoint_pc, trap_size);
    if (peak_detach_controller_signal_write_memory(breakpoint_u64,
                                                   trap,
                                                   trap_size) != 0) {
        PeakDetachStatus status = peak_detach_controller_errno_status();
        if (status_out != NULL)
            *status_out = status;
        /* The helper may have written the trap before reporting protection or
         * verification failure. Do not resume without proved restoration. */
        peak_detach_controller_mark_helper_fatal("signal breakpoint install", status);
        return FALSE;
    }

    peak_detach_controller_signal_observe_forward_effect(
        PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE);
    atomic_store_explicit(&slot->evacuate_breakpoint_pc,
                          breakpoint_pc,
                          memory_order_release);
    atomic_store_explicit(&slot->evacuate_status, 0, memory_order_release);
    atomic_store_explicit(&slot->evacuated_epoch, 0, memory_order_release);
    atomic_store_explicit(&slot->evacuate_started_epoch, 0, memory_order_release);
    atomic_store_explicit(&slot->evacuate_epoch, epoch, memory_order_release);
    peak_detach_controller_signal_wake_release_waiters();

    double deadline = peak_detach_controller_monotonic_second() +
        ((double)PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS / 1000.0);
    for (;;) {
        if (atomic_load_explicit(&slot->evacuated_epoch, memory_order_acquire) == epoch) {
            break;
        }
        if (atomic_load_explicit(&slot->evacuate_status, memory_order_acquire) < 0) {
            if (peak_detach_controller_signal_write_memory(breakpoint_u64,
                                                           original,
                                                           trap_size) != 0) {
                PeakDetachStatus restore_status = peak_detach_controller_errno_status();
                peak_detach_controller_mark_helper_fatal(
                    "signal breakpoint abort restore failure",
                    restore_status);
                if (status_out != NULL) {
                    *status_out = restore_status;
                }
                return FALSE;
            }
            /* An unrelated trap is parked, and the original instruction has
             * been restored and verified. Only this reversible effect can
             * be cleared; preserve earlier effects and contamination policy. */
            (void)peak_detach_controller_signal_check_contamination(status_out);
            signal_forward_effect_started = previous_effect;
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }
        if (peak_detach_controller_monotonic_second() >= deadline) {
            (void)peak_detach_controller_signal_write_memory(breakpoint_u64,
                                                             original,
                                                             trap_size);
            peak_detach_controller_mark_helper_fatal(
                "signal breakpoint evacuation timeout",
                PEAK_DETACH_STATUS_TIMEOUT);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_TIMEOUT;
            }
            return FALSE;
        }
        usleep(1000);
    }

    if (peak_detach_controller_signal_write_memory(breakpoint_u64,
                                                   original,
                                                   trap_size) != 0) {
        PeakDetachStatus restore_status = peak_detach_controller_errno_status();
        peak_detach_controller_mark_helper_fatal(
            "signal breakpoint restore failure",
            restore_status);
        if (status_out != NULL) {
            *status_out = restore_status;
        }
        return FALSE;
    }

#ifdef PEAK_ENABLE_TEST_HOOKS
    extern void peak_test_after_signal_temp_restore(void) __attribute__((weak));
    if (peak_test_after_signal_temp_restore != NULL)
        peak_test_after_signal_temp_restore();
#endif
    atomic_store_explicit(&slot->evacuate_epoch, 0, memory_order_release);
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static gboolean
peak_detach_controller_signal_evacuate(uint32_t instruction_count,
                                       PeakDetachHelperInstruction* instructions,
                                       PeakDetachStatus* status_out)
{
    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    if (epoch == 0) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_SET_PC) {
            PeakDetachSignalSlot* slot =
                peak_detach_controller_signal_find_slot((pid_t)instruction->tid,
                                                        epoch);
            if (slot == NULL ||
                atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) != epoch) {
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_ERROR;
                }
                return FALSE;
            }
        } else if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY) {
            if (instruction->address == 0 || instruction->size == 0 ||
                instruction->size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES) {
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_ERROR;
                }
                return FALSE;
            }
        } else if (instruction->action ==
                   PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE) {
            if (!peak_detach_controller_signal_breakpoint_can_evac() ||
                instruction->tid <= 0 || instruction->address == 0 ||
                instruction->size == 0 ||
                instruction->size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
                instruction->address + instruction->size < instruction->address) {
                peak_detach_controller_note_failure_detail(
                    "signal-evac-validation",
                    instruction != NULL ? (long)instruction->tid : 0,
                    instruction != NULL ? (uintptr_t)instruction->address : 0,
                    instruction != NULL ? (uintptr_t)instruction->size : 0);
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                }
                return FALSE;
            }
        } else {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }
    }

    double verify_deadline = peak_detach_controller_monotonic_second() +
        ((double)PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS / 1000.0);
    if (!peak_detach_controller_signal_verify_no_unheld_threads(
            (pid_t)syscall(SYS_gettid),
            epoch,
            TRUE,
            TRUE,
            "signal-unheld-before-evac",
            verify_deadline,
            status_out)) {
        return FALSE;
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action ==
            PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE &&
            !peak_detach_controller_signal_temp_breakpoint_out_of_range(
                instruction,
                epoch,
                status_out)) {
            return FALSE;
        }
    }

    verify_deadline = peak_detach_controller_monotonic_second() +
        ((double)PEAK_DETACH_CONTROLLER_IO_TIMEOUT_MS / 1000.0);
    if (!peak_detach_controller_signal_verify_no_unheld_threads(
            (pid_t)syscall(SYS_gettid),
            epoch,
            TRUE,
            TRUE,
            "signal-unheld-after-evac",
            verify_deadline,
            status_out)) {
        return FALSE;
    }

    if (!peak_detach_controller_signal_check_contamination(status_out))
        return FALSE;

    gboolean mutation_started = FALSE;
    for (uint32_t i = 0; i < instruction_count; i++) {
        PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY) {
            if (!peak_detach_controller_signal_check_contamination(status_out))
                return FALSE;
            peak_detach_controller_signal_begin_forward_effect();
            (void)peak_detach_controller_signal_check_contamination(status_out);
            mutation_started = TRUE;
            if (peak_detach_controller_signal_write_memory(instruction->address,
                                                           instruction->bytes,
                                                           instruction->size) != 0) {
                PeakDetachStatus status = peak_detach_controller_errno_status();
                if (status_out != NULL) {
                    *status_out = status;
                }
                if (mutation_started) {
                    peak_detach_controller_mark_helper_fatal("signal evacuate",
                                                             status);
                }
                return FALSE;
            }
            peak_detach_controller_signal_observe_forward_effect(
                PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY);
        }
    }

    for (uint32_t i = 0; i < instruction_count; i++) {
        PeakDetachHelperInstruction* instruction = &instructions[i];
        if (instruction->action == PEAK_DETACH_HELPER_INSTRUCTION_SET_PC) {
            PeakDetachSignalSlot* slot =
                peak_detach_controller_signal_find_slot((pid_t)instruction->tid,
                                                        epoch);
            if (!peak_detach_controller_signal_check_contamination(status_out))
                return FALSE;
            peak_detach_controller_signal_begin_forward_effect();
            (void)peak_detach_controller_signal_check_contamination(status_out);
            atomic_store_explicit(&slot->new_pc,
                                  (uintptr_t)instruction->pc,
                                  memory_order_release);
            atomic_store_explicit(&slot->rewrite_status,
                                  0,
                                  memory_order_release);
            atomic_store_explicit(&slot->rewrite_epoch,
                                  epoch,
                                  memory_order_release);
            peak_detach_controller_signal_observe_forward_effect(
                PEAK_DETACH_HELPER_INSTRUCTION_SET_PC);
        }
    }

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
/* Exercise the real evacuation protocol on a real arrived owned slot only. */
gboolean
peak_detach_controller_test_signal_effect(long tid, int action, uintptr_t begin,
                                          size_t size, uintptr_t *sampled_pc_out,
                                          gboolean *published_out)
{
    peak_detach_controller_lock_mutation_guard();
    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    PeakDetachSignalSlot *slot =
        peak_detach_controller_signal_find_slot((pid_t)tid, epoch);
    if (epoch == 0 || slot == NULL ||
        atomic_load_explicit(&slot->arrived_epoch, memory_order_acquire) != epoch)
        goto invalid;
    uintptr_t pc = atomic_load_explicit(&slot->pc, memory_order_acquire);
    *sampled_pc_out = pc;
    if (pc < begin || pc >= begin + size)
        goto invalid;
    PeakDetachHelperInstruction instruction = {0};
    instruction.tid = tid;
    instruction.action = action;
    instruction.address = begin;
    instruction.size = size;
    instruction.pc = pc; /* Identity only: never redirect to an invented PC. */
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    PeakDetachHelperInstruction instructions[2] = {instruction, instruction};
    uint32_t count = 1;
    if (getenv("PEAK_TEST_MULTI_TEMP_FAILURE") != NULL) {
        /* The live coordinator has no owned signal slot. The first real
         * worker evacuation completes before this second slot check fails. */
        instructions[1].tid = (long)syscall(SYS_gettid);
        count = 2;
    }
    gboolean ok = peak_detach_controller_evacuate_backend(PEAK_DETACH_HOLD_BACKEND_SIGNAL,
                                                          count, instructions, &status);
    *published_out =
        atomic_load_explicit(&slot->rewrite_epoch, memory_order_acquire) == epoch &&
        atomic_load_explicit(&slot->new_pc, memory_order_acquire) == pc;
    peak_detach_controller_unlock_mutation_guard();
    return ok;

invalid:
    peak_detach_controller_unlock_mutation_guard();
    return FALSE;
}

gboolean
peak_detach_controller_test_signal_pc_published(long tid)
{
    int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
    PeakDetachSignalSlot *slot =
        peak_detach_controller_signal_find_slot((pid_t)tid, epoch);
    return epoch != 0 && slot != NULL &&
           atomic_load_explicit(&slot->rewrite_epoch, memory_order_acquire) == epoch &&
           atomic_load_explicit(&slot->new_pc, memory_order_acquire) ==
               atomic_load_explicit(&slot->pc, memory_order_acquire);
}
#endif

static gboolean
peak_detach_controller_resume_backend(PeakDetachHoldBackend backend,
                                      PeakDetachStatus* status_out)
{
    if (backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL)
        (void)peak_detach_controller_signal_check_contamination(status_out);
    /* No more code mutation follows this point; do not hold the gate while
     * resumed application signal handlers can enter filesystem-stat calls. */
    peak_filesystem_stat_guard_resume();
    gboolean ok = backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL ?
        peak_detach_controller_signal_release(status_out) :
        peak_detach_controller_send_resume(status_out);
    if (ok) peak_filesystem_stat_guard_resume();
    return ok;
}

static gboolean
peak_detach_controller_evacuate_backend(PeakDetachHoldBackend backend,
                                        uint32_t instruction_count,
                                        PeakDetachHelperInstruction* instructions,
                                        PeakDetachStatus* status_out)
{
    if (backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL) {
        gboolean ok = peak_detach_controller_signal_evacuate(instruction_count,
                                                             instructions, status_out);
        if (!ok && signal_forward_effect_started)
            peak_detach_controller_mark_helper_fatal(
                "signal evacuation incomplete after forward effect",
                status_out != NULL ? *status_out : PEAK_DETACH_STATUS_ERROR);
        return ok;
    }
    return peak_detach_controller_send_evacuate(instruction_count,
                                               instructions,
                                               status_out);
}


static PeakDetachPhysicalPatchRecord*
peak_detach_controller_find_physical_patch_record(size_t hook_id,
                                                  gboolean create)
{
    PeakDetachPhysicalPatchRecord* free_record = NULL;

    for (size_t i = 0; i < PEAK_DETACH_MAX_PHYSICAL_PATCH_RECORDS; i++) {
        PeakDetachPhysicalPatchRecord* record = &physical_patch_records[i];
        if (record->used && record->hook_id == hook_id) {
            return record;
        }
        if (!record->used && free_record == NULL) {
            free_record = record;
        }
    }

    if (!create || free_record == NULL) {
        return NULL;
    }

    memset(free_record, 0, sizeof(*free_record));
    free_record->used = TRUE;
    free_record->hook_id = hook_id;
    return free_record;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
size_t
peak_detach_controller_test_physical_record_snapshot(size_t hook_id, unsigned char *bytes,
                                                     size_t capacity)
{
    const size_t length = 1 + sizeof(size_t) + sizeof(uintptr_t) + sizeof(uint32_t) +
                          PEAK_DETACH_HELPER_MAX_PATCH_BYTES;
    if (capacity < length)
        return 0;
    memset(bytes, 0, length);
    PeakDetachPhysicalPatchRecord *record =
        peak_detach_controller_find_physical_patch_record(hook_id, FALSE);
    if (record != NULL) {
        size_t offset = 0;
        bytes[offset++] = record->used ? 1 : 0;
        memcpy(bytes + offset, &record->hook_id, sizeof(record->hook_id));
        offset += sizeof(record->hook_id);
        uintptr_t address = (uintptr_t)record->function_address;
        memcpy(bytes + offset, &address, sizeof(address));
        offset += sizeof(address);
        memcpy(bytes + offset, &record->patch_size, sizeof(record->patch_size));
        offset += sizeof(record->patch_size);
        memcpy(bytes + offset, record->active_patch, sizeof(record->active_patch));
    }
    return length;
}
#endif

static double
peak_detach_controller_monotonic_second(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }

    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static void
peak_detach_controller_note_stop_window_started(void)
{
    held_mutation_started_at = peak_detach_controller_monotonic_second();
}

static void
peak_detach_controller_accounting_begin_publication(void)
{
    atomic_fetch_add_explicit(&peak_detach_accounting_sequence,
                              1,
                              memory_order_seq_cst);
}

static void
peak_detach_controller_accounting_end_publication(void)
{
    atomic_fetch_add_explicit(&peak_detach_accounting_sequence,
                              1,
                              memory_order_seq_cst);
}

static void
peak_detach_controller_accounting_add_saturated(
    _Atomic unsigned long long* counter,
    unsigned long long delta)
{
    const unsigned long long max_published = ULLONG_MAX - 1;
    unsigned long long current =
        atomic_load_explicit(counter, memory_order_seq_cst);

    for (;;) {
        unsigned long long next = current;

        if (delta > 0 && current < max_published) {
            next = max_published - current < delta ?
                max_published :
                current + delta;
        }
        if (atomic_compare_exchange_weak_explicit(counter,
                                                  &current,
                                                  next,
                                                  memory_order_seq_cst,
                                                  memory_order_seq_cst)) {
            return;
        }
    }
}

static unsigned long long
peak_detach_controller_elapsed_stop_window_ns(void)
{
    if (held_mutation_started_at > 0.0) {
        double elapsed_s =
            peak_detach_controller_monotonic_second() -
            held_mutation_started_at;
        return peak_detach_controller_seconds_to_ns(elapsed_s);
    }
    return 0;
}

static void
peak_detach_controller_publish_stop_window_accounting(
    unsigned long long elapsed_ns,
    gboolean completed)
{
    if (elapsed_ns == ULLONG_MAX) {
        elapsed_ns = ULLONG_MAX - 1;
    }

    peak_detach_controller_accounting_begin_publication();
    peak_detach_controller_accounting_add_saturated(
        &peak_detach_accounting_stop_window_wall_ns,
        elapsed_ns);
    peak_detach_controller_accounting_add_saturated(
        completed ? &peak_detach_accounting_completed_stop_window_count :
                    &peak_detach_accounting_failed_stop_window_count,
        1);
    peak_detach_controller_accounting_end_publication();
}

static void
peak_detach_controller_note_stop_window_finished(void)
{
    unsigned long long elapsed_ns =
        peak_detach_controller_elapsed_stop_window_ns();

    if (held_mutation_started_at > 0.0) {
        peak_detach_controller_publish_stop_window_accounting(elapsed_ns,
                                                              TRUE);
        last_stop_window_us = (double)elapsed_ns / 1000.0;
    }
    held_mutation_started_at = 0.0;
}

static void
peak_detach_controller_note_stop_window_failed(void)
{
    unsigned long long elapsed_ns =
        peak_detach_controller_elapsed_stop_window_ns();

    if (held_mutation_started_at > 0.0) {
        peak_detach_controller_publish_stop_window_accounting(elapsed_ns,
                                                              FALSE);
    }
    held_mutation_started_at = 0.0;
}

static gboolean
peak_detach_controller_append_write_instruction(PeakDetachHeldMutation* mutation,
                                                gpointer address,
                                                const uint8_t* bytes,
                                                uint32_t size)
{
    if (address == NULL || bytes == NULL || size == 0 ||
        size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
        mutation->instruction_count >= PEAK_DETACH_HELPER_MAX_INSTRUCTIONS) {
        return FALSE;
    }

    PeakDetachHelperInstruction* instruction =
        &mutation->instructions[mutation->instruction_count++];
    memset(instruction, 0, sizeof(*instruction));
    instruction->tid = 0;
    instruction->action = PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY;
    instruction->address = (uint64_t)(uintptr_t)address;
    instruction->size = size;
    memcpy(instruction->bytes, bytes, size);
    return TRUE;
}

static gboolean
peak_detach_controller_pointer_in_range(gpointer pointer,
                                        gpointer start,
                                        size_t size)
{
    uintptr_t value = (uintptr_t)pointer;
    uintptr_t begin = (uintptr_t)start;
    uintptr_t end;

    if (pointer == NULL || start == NULL || size == 0) {
        return FALSE;
    }

    end = begin + (uintptr_t)size;
    return end >= begin && value >= begin && value < end;
}

static gboolean
peak_detach_controller_pointer_between(gpointer pointer,
                                       gpointer start,
                                       gpointer end)
{
    uintptr_t value = (uintptr_t)pointer;
    uintptr_t begin = (uintptr_t)start;
    uintptr_t finish = (uintptr_t)end;

    if (pointer == NULL || start == NULL || end == NULL || finish <= begin) {
        return FALSE;
    }

    return value >= begin && value < finish;
}

static gboolean
peak_detach_controller_append_single_step_out_of_range_instruction(
    PeakDetachHeldMutation* mutation,
    pid_t tid,
    gpointer address,
    uint32_t size)
{
    if (mutation == NULL || tid <= 0 || address == NULL || size == 0 ||
        size > PEAK_DETACH_HELPER_MAX_PATCH_BYTES ||
        mutation->instruction_count >= PEAK_DETACH_HELPER_MAX_INSTRUCTIONS) {
        return FALSE;
    }

    PeakDetachHelperInstruction* instruction =
        &mutation->instructions[mutation->instruction_count++];
    memset(instruction, 0, sizeof(*instruction));
    instruction->tid = tid;
    instruction->action =
        PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE;
    instruction->address = (uint64_t)(uintptr_t)address;
    instruction->size = size;
    return TRUE;
}

static gboolean
peak_detach_controller_capture_gum_snapshot(const PeakDetachRequest* request,
                                            PeakDetachGumSnapshot* snapshot,
                                            PeakDetachStatus* status_out)
{
    memset(snapshot, 0, sizeof(*snapshot));

    gboolean needs_existing_hook_context =
        request->operation == PEAK_DETACH_OPERATION_DETACH ||
        request->operation == PEAK_DETACH_OPERATION_REATTACH ||
        request->operation == PEAK_DETACH_OPERATION_SHUTDOWN ||
        request->operation == PEAK_DETACH_OPERATION_REVERT;

    if (gum_interceptor_peak_get_pc_diagnostics(request->interceptor,
                                                request->function_address,
                                                request->operation == PEAK_DETACH_OPERATION_ATTACH
                                                    ? NULL : request->listener,
                                                &snapshot->diagnostics)) {
        snapshot->has_context = TRUE;
    } else if (needs_existing_hook_context) {
        peak_detach_controller_note_failure_detail(
            "gum-diagnostics-missing",
            0,
            (uintptr_t)request->function_address,
            (uintptr_t)request->operation);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
        }
        return FALSE;
    }

    if (request->operation == PEAK_DETACH_OPERATION_DETACH ||
        request->operation == PEAK_DETACH_OPERATION_SHUTDOWN ||
        request->operation == PEAK_DETACH_OPERATION_REVERT) {
        if (!gum_interceptor_peak_get_function_patch(request->interceptor,
                                                     request->function_address,
                                                     request->listener,
                                                     snapshot->active_patch,
                                                     snapshot->original_prologue,
                                                     &snapshot->prologue_len)) {
            peak_detach_controller_note_failure_detail(
                "gum-patch-missing",
                0,
                (uintptr_t)request->function_address,
                (uintptr_t)request->operation);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
            }
            return FALSE;
        }
        snapshot->has_patch = TRUE;
    }

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static GumPeakPcState
peak_detach_controller_classify_pc_from_snapshot(
    const PeakDetachGumSnapshot* gum_snapshot,
    gpointer pc)
{
    const GumPeakPcDiagnostics* diagnostics = &gum_snapshot->diagnostics;
    uintptr_t slice_start;
    uintptr_t slice_end;

    if (pc == NULL) {
        return GUM_PEAK_PC_UNKNOWN;
    }

    if (!gum_snapshot->has_context) {
        return GUM_PEAK_PC_SAFE;
    }

    if (peak_detach_controller_pointer_in_range(
            pc,
            diagnostics->function_address,
            diagnostics->overwritten_prologue_len)) {
        return GUM_PEAK_PC_AT_PATCH_ENTRY;
    }

    if (peak_detach_controller_pointer_in_range(pc,
                                                diagnostics->enter_thunk_start,
                                                diagnostics->enter_thunk_size) ||
        peak_detach_controller_pointer_in_range(pc,
                                                diagnostics->leave_thunk_start,
                                                diagnostics->leave_thunk_size) ||
        peak_detach_controller_pointer_in_range(
            pc,
            diagnostics->fast_overlay_dispatch_start,
            diagnostics->fast_overlay_dispatch_size) ||
        peak_detach_controller_pointer_in_range(
            pc,
            diagnostics->fast_listener_dispatch_start,
            diagnostics->fast_listener_dispatch_size)) {
        return GUM_PEAK_PC_IN_DISPATCH;
    }

    if (diagnostics->trampoline_slice_start == NULL ||
        diagnostics->trampoline_slice_size == 0) {
        return GUM_PEAK_PC_SAFE;
    }

    if (!peak_detach_controller_pointer_in_range(
            pc,
            diagnostics->trampoline_slice_start,
            diagnostics->trampoline_slice_size)) {
        return GUM_PEAK_PC_SAFE;
    }

    if (peak_detach_controller_pointer_between(
            pc,
            diagnostics->on_enter_trampoline,
            diagnostics->on_leave_trampoline)) {
        return GUM_PEAK_PC_IN_ENTER_TRAMPOLINE;
    }

    if (peak_detach_controller_pointer_between(
            pc,
            diagnostics->on_leave_trampoline,
            diagnostics->on_invoke_trampoline)) {
        return GUM_PEAK_PC_IN_LEAVE_TRAMPOLINE;
    }

    if (diagnostics->on_invoke_trampoline == NULL) {
        return GUM_PEAK_PC_UNKNOWN;
    }

    slice_start = (uintptr_t)diagnostics->trampoline_slice_start;
    slice_end = slice_start + (uintptr_t)diagnostics->trampoline_slice_size;
    if (slice_end < slice_start ||
        (uintptr_t)diagnostics->on_invoke_trampoline >= slice_end) {
        return GUM_PEAK_PC_UNKNOWN;
    }

    if (peak_detach_controller_pointer_in_range(
            pc,
            diagnostics->on_invoke_trampoline,
            (size_t)(slice_end -
                     (uintptr_t)diagnostics->on_invoke_trampoline))) {
        return GUM_PEAK_PC_IN_INVOKE_TRAMPOLINE;
    }

    return GUM_PEAK_PC_UNKNOWN;
}

static gpointer
peak_detach_controller_safe_pc_from_snapshot(
    const PeakDetachGumSnapshot* snapshot,
    gpointer pc,
    GumPeakPcState state)
{
    if (state == GUM_PEAK_PC_IN_ENTER_TRAMPOLINE &&
        pc == snapshot->diagnostics.on_enter_trampoline) {
        return snapshot->diagnostics.function_address;
    }

    return NULL;
}

static gpointer
peak_detach_controller_canonical_function_address(
    const PeakDetachRequest* request,
    const PeakDetachGumSnapshot* snapshot)
{
    if (snapshot != NULL &&
        snapshot->has_context &&
        snapshot->diagnostics.function_address != NULL) {
        return snapshot->diagnostics.function_address;
    }

    if (request != NULL && request->blocked_pc_start != NULL &&
        request->blocked_pc_size > 0) {
        return request->blocked_pc_start;
    }

    return request != NULL ? request->function_address : NULL;
}

static gboolean
peak_detach_controller_append_physical_patch(const PeakDetachRequest* request,
                                             const PeakDetachGumSnapshot* snapshot,
                                             PeakDetachHeldMutation* mutation,
                                             PeakDetachStatus* status_out)
{
#if defined(PEAK_ATTACH_RUNTIME)
    for (size_t i = 0; i < attach_stage_count; i++) {
        PeakAttachStage* stage = &attach_stages[i];
        if (stage->interceptor != request->interceptor || stage->address != request->function_address)
            continue;
        if (memcmp(stage->canonical, stage->original, stage->size) != 0 ||
            !peak_detach_controller_append_write_instruction(mutation,
                stage->canonical, stage->active, stage->size)) {
            if (status_out != NULL) *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
            return FALSE;
        }
        mutation->uses_physical_patch = TRUE;
        mutation->mutates_entry_bytes = TRUE;
        mutation->mutates_gum_metadata = FALSE;
        mutation->frees_listener_state = FALSE;
        return TRUE;
    }
#endif
    if (request->operation != PEAK_DETACH_OPERATION_DETACH &&
        request->operation != PEAK_DETACH_OPERATION_REATTACH &&
        request->operation != PEAK_DETACH_OPERATION_SHUTDOWN &&
        request->operation != PEAK_DETACH_OPERATION_REVERT) {
        return TRUE;
    }

    gpointer patch_address =
        peak_detach_controller_canonical_function_address(request, snapshot);

    if (request->operation == PEAK_DETACH_OPERATION_REATTACH) {
        PeakDetachPhysicalPatchRecord* record =
            peak_detach_controller_find_physical_patch_record(request->hook_id,
                                                              FALSE);
        if (record == NULL || record->patch_size == 0 ||
            record->function_address != patch_address) {
            peak_detach_controller_note_failure_detail(
                "reattach-patch-record-missing",
                0,
                (uintptr_t)patch_address,
                record != NULL ? (uintptr_t)record->patch_size : 0);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
            }
            return FALSE;
        }

        if (!peak_detach_controller_append_write_instruction(mutation,
                                                             patch_address,
                                                             record->active_patch,
                                                             record->patch_size)) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }
        mutation->uses_physical_patch = TRUE;
        mutation->mutates_entry_bytes = TRUE;
        return TRUE;
    }

    if (!snapshot->has_patch || snapshot->prologue_len == 0 ||
        snapshot->prologue_len > PEAK_DETACH_HELPER_MAX_PATCH_BYTES) {
        peak_detach_controller_note_failure_detail(
            "physical-patch-size-invalid",
            0,
            (uintptr_t)request->function_address,
            (uintptr_t)snapshot->prologue_len);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
        }
        return FALSE;
    }

    PeakDetachPhysicalPatchRecord* detach_record = NULL;
    gboolean detach_record_created = FALSE;

    if (request->operation == PEAK_DETACH_OPERATION_DETACH) {
        detach_record =
            peak_detach_controller_find_physical_patch_record(request->hook_id,
                                                              FALSE);
        if (detach_record == NULL) {
            detach_record = peak_detach_controller_find_physical_patch_record(
                request->hook_id,
                TRUE);
            detach_record_created = TRUE;
        }
        if (detach_record == NULL) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }
    }

    if (!peak_detach_controller_append_write_instruction(mutation,
                                                         patch_address,
                                                         snapshot->original_prologue,
                                                         (uint32_t)snapshot->prologue_len)) {
        if (detach_record_created) {
            memset(detach_record, 0, sizeof(*detach_record));
        }
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    if (detach_record != NULL) {
        detach_record->function_address = patch_address;
        detach_record->patch_size = (uint32_t)snapshot->prologue_len;
        memcpy(detach_record->active_patch,
               snapshot->active_patch,
               snapshot->prologue_len);
    }

    mutation->uses_physical_patch = TRUE;
    mutation->mutates_entry_bytes = TRUE;
    return TRUE;
}

static void
peak_detach_controller_init_mutation_semantics(
    PeakDetachHeldMutation* mutation,
    PeakDetachOperation operation)
{
    /* Gum-PC safe-no-action is guarded by these semantics, not operation names. */
    mutation->mutates_entry_bytes = FALSE;
    mutation->mutates_gum_metadata = TRUE;
    mutation->frees_listener_state = TRUE;
    mutation->requires_target_entry_idle = FALSE;

    switch (operation) {
        case PEAK_DETACH_OPERATION_DETACH:
        case PEAK_DETACH_OPERATION_REATTACH:
            mutation->mutates_entry_bytes = TRUE;
            mutation->mutates_gum_metadata = FALSE;
            mutation->frees_listener_state = FALSE;
            break;

        case PEAK_DETACH_OPERATION_ATTACH:
        case PEAK_DETACH_OPERATION_SHUTDOWN:
        case PEAK_DETACH_OPERATION_REPLACE:
        case PEAK_DETACH_OPERATION_REVERT:
            mutation->mutates_entry_bytes = TRUE;
            mutation->mutates_gum_metadata = TRUE;
            mutation->frees_listener_state =
                operation == PEAK_DETACH_OPERATION_SHUTDOWN;
            mutation->requires_target_entry_idle =
                operation != PEAK_DETACH_OPERATION_SHUTDOWN;
            break;

        default:
            break;
    }
}

static gboolean
peak_detach_controller_mutation_is_physical_entry_bytes_only(
    const PeakDetachHeldMutation* mutation)
{
    return mutation->mutates_entry_bytes &&
           !mutation->mutates_gum_metadata &&
           !mutation->frees_listener_state;
}

static gboolean
peak_detach_controller_classify_stopped_threads(
    const PeakDetachRequest* request,
    const PeakDetachGumSnapshot* snapshot,
    PeakDetachHoldBackend backend,
    PeakDetachHelperThreadSnapshot* snapshots,
    uint32_t snapshot_count,
    PeakDetachHeldMutation* mutation,
    PeakDetachStatus* status_out)
{
    mutation->instruction_count = 0;
    mutation->uses_physical_patch = FALSE;
    mutation->operation = request->operation;
    peak_detach_controller_init_mutation_semantics(mutation,
                                                   request->operation);

    for (uint32_t i = 0; i < snapshot_count; i++) {
        PeakDetachHelperThreadSnapshot* thread_snapshot = &snapshots[i];
        GumPeakPcState state = GUM_PEAK_PC_UNKNOWN;
        gpointer pc = (gpointer)(uintptr_t)thread_snapshot->pc;
        gpointer function_address =
            peak_detach_controller_canonical_function_address(request,
                                                              snapshot);

        for (uint32_t j = 0; j < i; j++) {
            if (snapshots[j].tid == thread_snapshot->tid) {
                peak_detach_controller_note_failure_detail(
                    "duplicate-stopped-tid",
                    (long)thread_snapshot->tid,
                    (uintptr_t)pc,
                    0);
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_ERROR;
                }
                return FALSE;
            }
        }

        if (thread_snapshot->status != PEAK_DETACH_HELPER_THREAD_OK) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }

        if (peak_detach_controller_pointer_in_range(pc,
                                                    request->blocked_pc_start,
                                                    request->blocked_pc_size)) {
            peak_detach_controller_note_failure_detail(
                "blocked-pc",
                (long)thread_snapshot->tid,
                (uintptr_t)pc,
                (uintptr_t)request->blocked_pc_size);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
            }
            return FALSE;
        }

        if (mutation->requires_target_entry_idle &&
            peak_detach_controller_pointer_in_range(
                pc, function_address, GUM_PEAK_MAX_PROLOGUE_SIZE)) {
            peak_detach_controller_note_failure_detail(
                "entry-patch-live-pc",
                (long)thread_snapshot->tid,
                (uintptr_t)pc,
                (uintptr_t)GUM_PEAK_MAX_PROLOGUE_SIZE);
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
            }
            return FALSE;
        }

        state = peak_detach_controller_classify_pc_from_snapshot(snapshot,
                                                                pc);

        switch (state) {
            case GUM_PEAK_PC_SAFE:
                break;

            case GUM_PEAK_PC_AT_PATCH_ENTRY:
                if (request->operation == PEAK_DETACH_OPERATION_DETACH ||
                    request->operation == PEAK_DETACH_OPERATION_SHUTDOWN) {
                    if (pc == function_address) {
                        break;
                    }
                    peak_detach_controller_note_failure_detail(
                        request->operation == PEAK_DETACH_OPERATION_DETACH
                            ? "detach-patch-interior-pc"
                            : "shutdown-patch-interior-pc",
                        (long)thread_snapshot->tid,
                        (uintptr_t)pc,
                        (uintptr_t)snapshot->diagnostics.overwritten_prologue_len);
                    if (status_out != NULL) {
                        *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                    }
                    return FALSE;
                }
                if (request->operation == PEAK_DETACH_OPERATION_REATTACH) {
                    gsize prologue_len =
                        snapshot->diagnostics.overwritten_prologue_len;

                    if (pc == function_address) {
                        break;
                    }
                    if (backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL) {
                        int epoch = atomic_load_explicit(&signal_hold_epoch, memory_order_acquire);
                        PeakDetachSignalSlot* slot = peak_detach_controller_signal_find_slot(
                            (pid_t)thread_snapshot->tid, epoch);
                        if (slot == NULL || atomic_load_explicit(
                                &slot->evacuation_trap_blocked, memory_order_acquire)) {
                            peak_detach_controller_note_failure_detail(
                                "signal-evac-trap-blocked", (long)thread_snapshot->tid,
                                (uintptr_t)pc, (uintptr_t)prologue_len);
                            if (status_out != NULL)
                                *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                            return FALSE;
                        }
                    }
                    if ((backend == PEAK_DETACH_HOLD_BACKEND_HELPER ||
                         (backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL &&
                          peak_detach_controller_signal_breakpoint_can_evac())) &&
                        prologue_len > 0 &&
                        prologue_len <= PEAK_DETACH_HELPER_MAX_PATCH_BYTES &&
                        peak_detach_controller_append_single_step_out_of_range_instruction(
                            mutation,
                            (pid_t)thread_snapshot->tid,
                            function_address,
                            (uint32_t)prologue_len)) {
                        break;
                    }
                    peak_detach_controller_note_failure_detail(
                        "reattach-prologue-no-evac",
                        (long)thread_snapshot->tid,
                        (uintptr_t)pc,
                        (uintptr_t)prologue_len);
                    if (status_out != NULL) {
                        *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                    }
                    return FALSE;
                }
                break;

            case GUM_PEAK_PC_IN_ENTER_TRAMPOLINE:
            case GUM_PEAK_PC_IN_INVOKE_TRAMPOLINE:
            case GUM_PEAK_PC_IN_LEAVE_TRAMPOLINE:
            case GUM_PEAK_PC_IN_DISPATCH: {
                if (peak_detach_controller_mutation_is_physical_entry_bytes_only(
                        mutation)) {
                    break;
                }

                gpointer safe_pc =
                    peak_detach_controller_safe_pc_from_snapshot(snapshot,
                                                                 pc,
                                                                 state);

                if (safe_pc == NULL ||
                    mutation->instruction_count >= PEAK_DETACH_HELPER_MAX_INSTRUCTIONS) {
                    peak_detach_controller_note_failure_detail(
                        "gum-metadata-no-safe-pc",
                        (long)thread_snapshot->tid,
                        (uintptr_t)pc,
                        (uintptr_t)state);
                    if (status_out != NULL) {
                        *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                    }
                    return FALSE;
                }

                PeakDetachHelperInstruction* instruction =
                    &mutation->instructions[mutation->instruction_count++];
                memset(instruction, 0, sizeof(*instruction));
                instruction->tid = thread_snapshot->tid;
                instruction->action = PEAK_DETACH_HELPER_INSTRUCTION_SET_PC;
                instruction->pc = (uint64_t)(uintptr_t)safe_pc;
                break;
            }

            case GUM_PEAK_PC_UNKNOWN:
            default:
                peak_detach_controller_note_failure_detail(
                    "pc-unknown",
                    (long)thread_snapshot->tid,
                    (uintptr_t)pc,
                    (uintptr_t)state);
                if (status_out != NULL) {
                    *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                }
                return FALSE;
        }
    }

    if (!peak_detach_controller_append_physical_patch(request,
                                                       snapshot,
                                                       mutation,
                                                       status_out)) {
        return FALSE;
    }

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static gboolean
peak_detach_controller_find_instruction_conflict(
    const PeakDetachHeldMutation* mutation,
    const PeakDetachHelperInstruction* candidate)
{
    for (uint32_t i = 0; i < mutation->instruction_count; i++) {
        const PeakDetachHelperInstruction* existing = &mutation->instructions[i];

        if (existing->action != candidate->action) {
            continue;
        }

        if (candidate->action == PEAK_DETACH_HELPER_INSTRUCTION_SET_PC &&
            existing->tid == candidate->tid) {
            return existing->pc != candidate->pc;
        }

        if (candidate->action ==
            PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE &&
            existing->tid == candidate->tid) {
            return existing->address != candidate->address ||
                   existing->size != candidate->size;
        }

        if (candidate->action == PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY &&
            peak_detach_controller_write_ranges_overlap(existing, candidate)) {
            if (existing->address == candidate->address &&
                existing->size == candidate->size &&
                memcmp(existing->bytes, candidate->bytes, candidate->size) == 0) {
                return FALSE;
            }
            return TRUE;
        }
    }

    return FALSE;
}

static gboolean
peak_detach_controller_instruction_is_duplicate(
    const PeakDetachHeldMutation* mutation,
    const PeakDetachHelperInstruction* candidate)
{
    for (uint32_t i = 0; i < mutation->instruction_count; i++) {
        const PeakDetachHelperInstruction* existing = &mutation->instructions[i];

        if (existing->action != candidate->action) {
            continue;
        }
        if (candidate->action == PEAK_DETACH_HELPER_INSTRUCTION_SET_PC &&
            existing->tid == candidate->tid &&
            existing->pc == candidate->pc) {
            return TRUE;
        }
        if (candidate->action ==
            PEAK_DETACH_HELPER_INSTRUCTION_SINGLE_STEP_OUT_OF_RANGE &&
            existing->tid == candidate->tid &&
            existing->address == candidate->address &&
            existing->size == candidate->size) {
            return TRUE;
        }
        if (candidate->action == PEAK_DETACH_HELPER_INSTRUCTION_WRITE_MEMORY &&
            existing->address == candidate->address &&
            existing->size == candidate->size &&
            memcmp(existing->bytes, candidate->bytes, candidate->size) == 0) {
            return TRUE;
        }
    }

    return FALSE;
}

static gboolean
peak_detach_controller_append_candidate_mutation(
    PeakDetachHeldMutation* aggregate,
    const PeakDetachHeldMutation* candidate,
    PeakDetachStatus* status_out)
{
    for (uint32_t i = 0; i < candidate->instruction_count; i++) {
        const PeakDetachHelperInstruction* instruction =
            &candidate->instructions[i];

        if (peak_detach_controller_find_instruction_conflict(aggregate,
                                                             instruction)) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
            }
            return FALSE;
        }
        if (peak_detach_controller_instruction_is_duplicate(aggregate,
                                                           instruction)) {
            continue;
        }
        if (aggregate->instruction_count >= PEAK_DETACH_HELPER_MAX_INSTRUCTIONS) {
            if (status_out != NULL) {
                *status_out = PEAK_DETACH_STATUS_ERROR;
            }
            return FALSE;
        }

        aggregate->instructions[aggregate->instruction_count++] = *instruction;
    }

    aggregate->uses_physical_patch =
        aggregate->uses_physical_patch || candidate->uses_physical_patch;
    aggregate->mutates_entry_bytes =
        aggregate->mutates_entry_bytes || candidate->mutates_entry_bytes;
    aggregate->mutates_gum_metadata =
        aggregate->mutates_gum_metadata || candidate->mutates_gum_metadata;
    aggregate->frees_listener_state =
        aggregate->frees_listener_state || candidate->frees_listener_state;
    aggregate->requires_target_entry_idle =
        aggregate->requires_target_entry_idle ||
        candidate->requires_target_entry_idle;
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static PeakDetachStatus
peak_detach_controller_empty_batch_status(const PeakDetachBatchResult* results,
                                          size_t result_count)
{
    gboolean all_unsupported = TRUE;

    for (size_t i = 0; i < result_count; i++) {
        if (results[i].status != PEAK_DETACH_STATUS_UNSUPPORTED) {
            all_unsupported = FALSE;
            break;
        }
    }

    return all_unsupported ? PEAK_DETACH_STATUS_UNSUPPORTED :
                             PEAK_DETACH_STATUS_CLASSIFY_FAILED;
}
#endif

void
peak_detach_controller_configure_trace_diagnostics(gboolean enabled)
{
#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    atomic_store_explicit(&trace_diagnostics_enabled,
                          enabled ? 1 : 0,
                          memory_order_release);
#else
    (void)enabled;
#endif
}

#ifdef PEAK_ATTACH_RUNTIME
gboolean
peak_detach_controller_prepare_pthread_bootstrap(
    const PeakDetachRequest* request, PeakDetachStatus* status_out)
{
    /* Do not advertise a creation gate until its listener really exists. The
     * helper repeatedly stops and verifies every peer, including creators that
     * crossed before the snapshot. The sole running controller must not create
     * threads until finish. ATTACH rejects live entry PCs without evacuation. */
    if (request == NULL || request->operation != PEAK_DETACH_OPERATION_ATTACH ||
        request->symbol_name == NULL ||
        strcmp(request->symbol_name, "pthread_create") != 0 ||
        peak_pthread_bootstrap_active) {
        if (status_out != NULL) *status_out = PEAK_DETACH_STATUS_ERROR;
        return FALSE;
    }
    peak_pthread_bootstrap_active = TRUE;
    gboolean prepared = peak_detach_controller_prepare_hook_mutation(request,
                                                                     status_out);
    peak_pthread_bootstrap_active = FALSE;
    if (!prepared) {
        peak_log_warn("[peak] attach pthread bootstrap could not stop the process safely; check ptrace permissions, an existing debugger, and PEAK_DETACH_HELPER\n");
    }
    return prepared;
}
#endif

gboolean
peak_detach_controller_prepare_hook_mutation_internal(const PeakDetachRequest* request,
                                             PeakDetachStatus* status_out)
{
    peak_detach_controller_clear_failure_detail();
#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
#endif
    if (!peak_detach_controller_validate_request(request, status_out)) {
        return FALSE;
    }

    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED;
        }
        return TRUE;
    }

#ifndef PEAK_HAVE_GUM_PEAK_PC_API
    if (!warned_missing_gum_api) {
        warned_missing_gum_api = TRUE;
        g_printerr("[peak] strict safe detach requested, but selected Frida Gum does not expose PEAK PC classification APIs; refusing Gum %s for hook %lu (%s)\n",
                   peak_detach_controller_operation_string(request->operation),
                   (unsigned long)request->hook_id,
                   request->symbol_name != NULL ? request->symbol_name : "<unknown>");
    }
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_MISSING_GUM_API;
    }
    return FALSE;
#else
    PeakDetachGumSnapshot gum_snapshot;
    PeakDetachHelperThreadSnapshot snapshots[PEAK_DETACH_HELPER_MAX_THREADS];
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    uint32_t snapshot_count = 0;

    peak_detach_controller_lock_mutation_guard();

    if (held_mutation.active) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
    /* A fork child can inherit buffers from an abandoned transaction.
     * Dispose of them outside atfork and before stopping its own peers. */
    peak_detach_controller_dispose_held_buffers();
    held_mutation_started_at = 0.0;

    PeakDetachRequestedBackend requested_backend =
        peak_detach_controller_requested_backend();
    PeakDetachHoldBackend stop_backend = PEAK_DETACH_HOLD_BACKEND_NONE;
    gboolean creation_gate_active = FALSE;
    gboolean auto_use_signal_backend =
        requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
        peak_detach_controller_auto_should_use_signal_backend();

    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_SIGNAL ||
        auto_use_signal_backend) {
        if (!peak_detach_controller_ensure_signal_backend(&status)) {
            if (status_out != NULL) {
                *status_out = status;
            }
            peak_detach_controller_unlock_mutation_guard();
            return FALSE;
        }
        stop_backend = PEAK_DETACH_HOLD_BACKEND_SIGNAL;
    } else if (!peak_detach_controller_ensure_helper(&status)) {
        if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
            peak_detach_controller_status_allows_auto_signal_fallback(status) &&
            peak_detach_controller_ensure_signal_backend(&status)) {
            stop_backend = PEAK_DETACH_HOLD_BACKEND_SIGNAL;
        } else {
            if (status_out != NULL) {
                *status_out = status;
            }
            peak_detach_controller_unlock_mutation_guard();
            return FALSE;
        }
    }

    if (!peak_detach_controller_capture_gum_snapshot(request,
                                                     &gum_snapshot,
                                                     &status)) {
        if (status_out != NULL) {
            *status_out = status;
        }
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }

    peak_detach_controller_begin_thread_creation_gate();
    creation_gate_active = TRUE;
    peak_detach_controller_test_delay_after_gate_begin();

    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL) {
        peak_detach_controller_note_stop_window_started();
        if (!peak_detach_controller_signal_stop_threads(snapshots,
                                                        &snapshot_count,
                                                        &status)) {
            peak_detach_controller_note_stop_window_failed();
            if (creation_gate_active) {
                peak_detach_controller_end_thread_creation_gate();
                creation_gate_active = FALSE;
            }
            if (status_out != NULL) {
                *status_out = status;
            }
            peak_detach_controller_unlock_mutation_guard();
            return FALSE;
        }
    } else {
        peak_detach_controller_note_stop_window_started();
        if (!peak_detach_controller_stop_threads(snapshots,
                                                 &snapshot_count,
                                                 &status)) {
            if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
                peak_detach_controller_status_allows_auto_signal_fallback(status)) {
                peak_detach_controller_close_helper();
                if (peak_detach_controller_ensure_signal_backend(&status) &&
                    peak_detach_controller_signal_stop_threads(snapshots,
                                                               &snapshot_count,
                                                               &status)) {
                    stop_backend = PEAK_DETACH_HOLD_BACKEND_SIGNAL;
                } else {
                    peak_detach_controller_note_stop_window_failed();
                    if (creation_gate_active) {
                        peak_detach_controller_end_thread_creation_gate();
                        creation_gate_active = FALSE;
                    }
                    if (status_out != NULL) {
                        *status_out = status;
                    }
                    peak_detach_controller_unlock_mutation_guard();
                    return FALSE;
                }
            } else {
                peak_detach_controller_note_stop_window_failed();
                if (creation_gate_active) {
                    peak_detach_controller_end_thread_creation_gate();
                    creation_gate_active = FALSE;
                }
                if (status_out != NULL) {
                    *status_out = status;
                }
                peak_detach_controller_unlock_mutation_guard();
                return FALSE;
            }
        } else {
            stop_backend = PEAK_DETACH_HOLD_BACKEND_HELPER;
        }

        if (stop_backend == PEAK_DETACH_HOLD_BACKEND_NONE) {
            peak_detach_controller_note_stop_window_failed();
            if (creation_gate_active) {
                peak_detach_controller_end_thread_creation_gate();
                creation_gate_active = FALSE;
            }
            if (status_out != NULL) {
                *status_out = status;
            }
            peak_detach_controller_unlock_mutation_guard();
            return FALSE;
        }
    }

    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL &&
        !peak_detach_controller_signal_check_contamination(&status)) {
        peak_detach_controller_signal_release_or_fatal(
            "signal contamination before mutation");
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active)
            peak_detach_controller_end_thread_creation_gate();
        peak_detach_controller_clear_held_mutation();
        if (status_out != NULL)
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
    PeakDetachPhysicalPatchRecord *scalar_record =
        peak_detach_controller_find_physical_patch_record(request->hook_id, FALSE);
    if (scalar_record == NULL) {
        for (size_t i = 0; i < PEAK_DETACH_MAX_PHYSICAL_PATCH_RECORDS; i++) {
            if (!physical_patch_records[i].used) {
                scalar_record = &physical_patch_records[i];
                break;
            }
        }
    }
    PeakDetachPhysicalPatchRecord scalar_record_before = {0};
    if (scalar_record != NULL)
        scalar_record_before = *scalar_record;
    if (!peak_detach_controller_classify_stopped_threads(request,
                                                        &gum_snapshot,
                                                        stop_backend,
                                                        snapshots,
                                                        snapshot_count,
                                                        &held_mutation,
                                                        &status)) {
        PeakDetachStatus resume_status = PEAK_DETACH_STATUS_ERROR;

        if (scalar_record != NULL)
            *scalar_record = scalar_record_before;
        if (!peak_detach_controller_resume_backend(stop_backend, &resume_status)) {
            peak_detach_controller_mark_helper_fatal("classify abort",
                                                     resume_status);
        }
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }

        if (status_out != NULL) {
            *status_out = status;
        }
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }

    if (held_mutation.instruction_count > 0 &&
        !peak_detach_controller_evacuate_backend(stop_backend,
                                                 held_mutation.instruction_count,
                                                 held_mutation.instructions,
                                                 &status)) {
        if (scalar_record != NULL)
            *scalar_record = scalar_record_before;
        if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL) {
            peak_detach_controller_signal_release_or_fatal("signal evacuate abort");
        }
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }
        peak_detach_controller_clear_held_mutation();
        if (status_out != NULL) {
            *status_out = status;
        }
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL &&
        !peak_detach_controller_signal_check_contamination(&status)) {
        if (scalar_record != NULL)
            *scalar_record = scalar_record_before;
        peak_detach_controller_signal_release_or_fatal(
            "signal contamination before mutation");
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active)
            peak_detach_controller_end_thread_creation_gate();
        peak_detach_controller_clear_held_mutation();
        if (status_out != NULL)
            *status_out = PEAK_DETACH_STATUS_UNSUPPORTED;
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
    /* Permission may let the caller mutate code even with no evacuation.
     * From this point contamination cannot use the unchanged-state refusal. */
    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL)
        signal_forward_effect_started = TRUE;
    held_mutation.instruction_count = 0;
    held_mutation.active = TRUE;
    held_mutation.backend = stop_backend;
    peak_signal_policy_push_migration_disabled();

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    peak_detach_controller_unlock_mutation_guard();
    return TRUE;
#endif
}

gboolean
peak_detach_controller_prepare_hook_mutation(const PeakDetachRequest* request,
                                             PeakDetachStatus* status_out)
{
#if defined(PEAK_ATTACH_RUNTIME) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
    peak_detach_controller_lock_mutation_guard();
    if (held_mutation.active || request == NULL || !peak_attach_prepare_stages(request, 1)) {
        if (status_out) *status_out = PEAK_DETACH_STATUS_ERROR;
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
#endif
    gboolean result = peak_detach_controller_prepare_hook_mutation_internal(request, status_out);
#if defined(PEAK_ATTACH_RUNTIME) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
    if (!result) peak_attach_finish_stages(FALSE);
    peak_detach_controller_unlock_mutation_guard();
#endif
    return result;
}

gboolean
peak_detach_controller_strict_batch_supported(void)
{
    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        return FALSE;
    }

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    return TRUE;
#else
    return FALSE;
#endif
}

size_t
peak_detach_controller_max_batch_requests(void)
{
    return PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS;
}

void
peak_detach_controller_warmup_backend(void)
{
#ifndef PEAK_HAVE_GUM_PEAK_PC_API
    return;
#else
    peak_detach_controller_init_strict_gate_wait_timeout();
    peak_detach_controller_cache_backend_configuration();
    peak_detach_controller_cache_helper_configuration();
    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        return;
    }

    PeakDetachRequestedBackend requested_backend =
        peak_detach_controller_requested_backend();
    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_SIGNAL) {
        return;
    }
    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO) {
        peak_detach_controller_lock_mutation_guard();
        gboolean use_signal = peak_detach_controller_auto_should_use_signal_backend();
        peak_detach_controller_unlock_mutation_guard();
        if (use_signal)
            return;
    }

    peak_detach_controller_init_atfork_once();
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    helper_warmup_active = TRUE;
    if (peak_detach_controller_ensure_helper(&status)) {
        helper_warmup_failed = FALSE;
        helper_warmup_status = PEAK_DETACH_STATUS_SAFE;
    } else {
        helper_warmup_failed = TRUE;
        helper_warmup_status =
            peak_detach_controller_status_allows_auto_signal_fallback(status)
                ? status
                : PEAK_DETACH_STATUS_UNSUPPORTED;
    }
    helper_warmup_active = FALSE;
#endif
}

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
static void
peak_detach_controller_restore_patch_records(
    const PeakDetachPhysicalPatchRecord* snapshot)
{
    if (snapshot != NULL) {
        memcpy(physical_patch_records, snapshot, sizeof(physical_patch_records));
    }
}
#endif

gboolean
peak_detach_controller_prepare_hook_mutation_batch_internal(
    const PeakDetachRequest* requests,
    size_t request_count,
    PeakDetachBatchResult* results,
    size_t* prepared_count_out,
    PeakDetachStatus* status_out)
{
    peak_detach_controller_clear_failure_detail();
#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
#endif
    if (prepared_count_out != NULL) {
        *prepared_count_out = 0;
    }

    if (requests == NULL || results == NULL || request_count == 0) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    for (size_t i = 0; i < request_count; i++) {
        results[i].prepared = FALSE;
        results[i].uses_physical_patch = FALSE;
        results[i].status = PEAK_DETACH_STATUS_ERROR;
    }

    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        for (size_t i = 0; i < request_count; i++) {
            results[i].status = PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED;
        }
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED;
        }
        return FALSE;
    }

#ifndef PEAK_HAVE_GUM_PEAK_PC_API
    if (!warned_missing_gum_api) {
        warned_missing_gum_api = TRUE;
        g_printerr("[peak] strict safe detach requested, but selected Frida Gum does not expose PEAK PC classification APIs; refusing batched Gum target mutations\n");
    }
    for (size_t i = 0; i < request_count; i++) {
        results[i].status = PEAK_DETACH_STATUS_MISSING_GUM_API;
    }
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_MISSING_GUM_API;
    }
    return FALSE;
#else
    size_t usable_count = request_count;
    PeakDetachBatchWorkspace* workspace;
    PeakDetachHelperThreadSnapshot snapshots[PEAK_DETACH_HELPER_MAX_THREADS];
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    PeakDetachPhysicalPatchRecord* physical_patch_snapshot = NULL;
    uint32_t snapshot_count = 0;
    PeakDetachRequestedBackend requested_backend =
        peak_detach_controller_requested_backend();
    PeakDetachHoldBackend stop_backend = PEAK_DETACH_HOLD_BACKEND_NONE;
    size_t valid_count = 0;
    size_t safe_count = 0;
    gboolean attach_only = TRUE;
    gboolean ambiguous_batch = FALSE;
    gboolean creation_gate_active = FALSE;

    if (usable_count > PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS) {
        usable_count = PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS;
        for (size_t i = usable_count; i < request_count; i++) {
            results[i].status = PEAK_DETACH_STATUS_ERROR;
        }
    }

    peak_detach_controller_lock_mutation_guard();

    /* A reentrant request can arrive while the current transaction has
     * parked peers. Reject it before entering the allocator. */
    if (held_mutation.active) {
        if (status_out != NULL)
            *status_out = PEAK_DETACH_STATUS_ERROR;
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
    /* A fork child can inherit buffers from an abandoned transaction.
     * Dispose of them outside atfork and before stopping its own peers. */
    peak_detach_controller_dispose_held_buffers();
    held_mutation_started_at = 0.0;

    workspace = calloc(1, sizeof(*workspace) +
                          usable_count * sizeof(*workspace->candidates));
    if (workspace == NULL) {
        if (status_out != NULL)
            *status_out = PEAK_DETACH_STATUS_ERROR;
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }

    PeakDetachBatchCandidate* candidates = workspace->candidates;

    for (size_t i = 0; i < usable_count; i++) {
        PeakDetachStatus request_status = PEAK_DETACH_STATUS_ERROR;

        if (requests[i].operation != PEAK_DETACH_OPERATION_ATTACH)
            attach_only = FALSE;

        if (!peak_detach_controller_validate_request(&requests[i],
                                                     &request_status)) {
            results[i].status = request_status;
            continue;
        }
        if (requests[i].operation != PEAK_DETACH_OPERATION_ATTACH &&
            requests[i].operation != PEAK_DETACH_OPERATION_DETACH &&
            requests[i].operation != PEAK_DETACH_OPERATION_REATTACH
#ifdef PEAK_ATTACH_RUNTIME
            && requests[i].operation != PEAK_DETACH_OPERATION_REPLACE
#endif
        ) {
            results[i].status = PEAK_DETACH_STATUS_UNSUPPORTED;
            continue;
        }

        candidates[i].valid = TRUE;
        results[i].status = PEAK_DETACH_STATUS_SAFE;
    }

    for (size_t i = 0; i < usable_count; i++) {
        if (!candidates[i].valid) {
            continue;
        }
        for (size_t j = i + 1; j < usable_count; j++) {
            if (!candidates[j].valid) {
                continue;
            }
            if (requests[i].hook_id == requests[j].hook_id ||
                requests[i].function_address == requests[j].function_address) {
                candidates[i].valid = FALSE;
                candidates[j].valid = FALSE;
                results[i].status = PEAK_DETACH_STATUS_UNSUPPORTED;
                results[j].status = PEAK_DETACH_STATUS_UNSUPPORTED;
            }
        }
    }

    for (size_t i = 0; i < usable_count; i++) {
        if (!candidates[i].valid) {
            continue;
        }
        if (requests[i].operation == PEAK_DETACH_OPERATION_REATTACH) {
            PeakDetachPhysicalPatchRecord* record =
                peak_detach_controller_find_physical_patch_record(
                    requests[i].hook_id,
                    FALSE);
            if (record == NULL || record->patch_size == 0) {
                peak_detach_controller_note_failure_detail(
                    "batch-reattach-patch-record-missing",
                    0,
                    (uintptr_t)requests[i].function_address,
                    record != NULL ? (uintptr_t)record->patch_size : 0);
                candidates[i].valid = FALSE;
                results[i].status = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
                continue;
            }
        }
        if (!peak_detach_controller_capture_gum_snapshot(&requests[i],
                                                         &candidates[i].snapshot,
                                                         &results[i].status)) {
            candidates[i].valid = FALSE;
            continue;
        }
        valid_count++;
    }

    if (valid_count > 1) {
        gboolean duplicate_indices[PEAK_DETACH_CONTROLLER_MAX_BATCH_REQUESTS] = { FALSE };

        for (size_t i = 0; i < usable_count; i++) {
            if (!candidates[i].valid) {
                continue;
            }
            gpointer address_i =
                peak_detach_controller_canonical_function_address(
                    &requests[i],
                    &candidates[i].snapshot);

            for (size_t j = i + 1; j < usable_count; j++) {
                if (!candidates[j].valid) {
                    continue;
                }
                gpointer address_j =
                    peak_detach_controller_canonical_function_address(
                        &requests[j],
                        &candidates[j].snapshot);

                if (requests[i].hook_id == requests[j].hook_id ||
                    address_i == address_j) {
                    peak_detach_controller_note_failure_detail(
                        "batch-canonical-duplicate",
                        0,
                        (uintptr_t)address_i,
                        (uintptr_t)address_j);
                    duplicate_indices[i] = TRUE;
                    duplicate_indices[j] = TRUE;
                }
            }
        }

        for (size_t i = 0; i < usable_count; i++) {
            if (!duplicate_indices[i] || !candidates[i].valid) {
                continue;
            }
            candidates[i].valid = FALSE;
            results[i].status = PEAK_DETACH_STATUS_UNSUPPORTED;
            if (valid_count > 0) {
                valid_count--;
            }
        }
    }

    if (valid_count == 0) {
        status = peak_detach_controller_empty_batch_status(results,
                                                           usable_count);
        goto fail_without_stop_locked;
    }

    gboolean auto_use_signal_backend =
        requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
        peak_detach_controller_auto_should_use_signal_backend();

    if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_SIGNAL ||
        auto_use_signal_backend) {
        if (!peak_detach_controller_ensure_signal_backend(&status)) {
            goto fail_all_locked;
        }
        stop_backend = PEAK_DETACH_HOLD_BACKEND_SIGNAL;
    } else if (!peak_detach_controller_ensure_helper(&status)) {
        if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
            peak_detach_controller_status_allows_auto_signal_fallback(status) &&
            peak_detach_controller_ensure_signal_backend(&status)) {
            stop_backend = PEAK_DETACH_HOLD_BACKEND_SIGNAL;
        } else {
            goto fail_all_locked;
        }
    }

    /* Initial attachment does not create or update a detach record. */
    if (!attach_only) {
        physical_patch_snapshot = malloc(sizeof(physical_patch_records));
        if (physical_patch_snapshot == NULL) {
            status = PEAK_DETACH_STATUS_ERROR;
            goto fail_all_locked;
        }
        memcpy(physical_patch_snapshot,
               physical_patch_records,
               sizeof(physical_patch_records));
    }

    peak_detach_controller_begin_thread_creation_gate();
    creation_gate_active = TRUE;
    peak_detach_controller_test_delay_after_gate_begin();
    peak_detach_controller_note_stop_window_started();
    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL) {
        if (!peak_detach_controller_signal_stop_threads(snapshots,
                                                        &snapshot_count,
                                                        &status)) {
            peak_detach_controller_note_stop_window_failed();
            goto fail_all_locked;
        }
    } else if (!peak_detach_controller_stop_threads(snapshots,
                                                    &snapshot_count,
                                                    &status)) {
        if (requested_backend == PEAK_DETACH_REQUESTED_BACKEND_AUTO &&
            peak_detach_controller_status_allows_auto_signal_fallback(status)) {
            peak_detach_controller_close_helper();
            if (peak_detach_controller_ensure_signal_backend(&status) &&
                peak_detach_controller_signal_stop_threads(snapshots,
                                                           &snapshot_count,
                                                           &status)) {
                stop_backend = PEAK_DETACH_HOLD_BACKEND_SIGNAL;
            } else {
                peak_detach_controller_note_stop_window_failed();
                goto fail_all_locked;
            }
        } else {
            peak_detach_controller_note_stop_window_failed();
            goto fail_all_locked;
        }
    } else {
        stop_backend = PEAK_DETACH_HOLD_BACKEND_HELPER;
    }

    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL &&
        !peak_detach_controller_signal_check_contamination(&status)) {
        peak_detach_controller_restore_patch_records(physical_patch_snapshot);
        peak_detach_controller_signal_release_or_fatal(
            "signal batch contamination before mutation");
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }
        status = PEAK_DETACH_STATUS_UNSUPPORTED;
        safe_count = 0;
        for (size_t i = 0; i < usable_count; i++) {
            results[i].status = PEAK_DETACH_STATUS_UNSUPPORTED;
            results[i].prepared = FALSE;
            results[i].uses_physical_patch = FALSE;
        }
        goto fail_after_stop_locked;
    }
    /* Assemble in the inactive mutation slot while holding the mutation guard. */
    peak_detach_controller_clear_held_mutation();
    for (size_t i = 0; i < usable_count; i++) {
        PeakDetachStatus candidate_status = PEAK_DETACH_STATUS_ERROR;

        if (!candidates[i].valid) {
            continue;
        }

        if (!peak_detach_controller_classify_stopped_threads(
                &requests[i],
                &candidates[i].snapshot,
                stop_backend,
                snapshots,
                snapshot_count,
                &workspace->scratch,
                &candidate_status)) {
            results[i].status = candidate_status;
            continue;
        }

        if (!peak_detach_controller_append_candidate_mutation(
                &held_mutation,
                &workspace->scratch,
                &candidate_status)) {
            ambiguous_batch = TRUE;
            status = candidate_status;
            break;
        }

        candidates[i].safe = TRUE;
        candidates[i].uses_physical_patch = workspace->scratch.uses_physical_patch;
        results[i].status = PEAK_DETACH_STATUS_SAFE;
        safe_count++;
    }

    if (ambiguous_batch) {
        PeakDetachStatus resume_status = PEAK_DETACH_STATUS_ERROR;

        peak_detach_controller_restore_patch_records(physical_patch_snapshot);
        if (!peak_detach_controller_resume_backend(stop_backend, &resume_status)) {
            peak_detach_controller_mark_helper_fatal("batch classify abort",
                                                     resume_status);
        }
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }
        for (size_t i = 0; i < usable_count; i++) {
            if (candidates[i].valid) {
                results[i].prepared = FALSE;
                results[i].uses_physical_patch = FALSE;
                results[i].status = status;
            }
        }
        goto fail_after_stop_locked;
    }

#ifdef PEAK_ATTACH_RUNTIME
    if (attach_stage_count != 0 && safe_count != usable_count)
        safe_count = 0;
#endif
    if (safe_count == 0) {
        PeakDetachStatus resume_status = PEAK_DETACH_STATUS_ERROR;

        peak_detach_controller_restore_patch_records(physical_patch_snapshot);
        if (!peak_detach_controller_resume_backend(stop_backend, &resume_status)) {
            peak_detach_controller_mark_helper_fatal("batch classify retry",
                                                     resume_status);
        }
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }
        status = PEAK_DETACH_STATUS_CLASSIFY_FAILED;
        goto fail_after_stop_locked;
    }

    if (held_mutation.instruction_count > 0 &&
        !peak_detach_controller_evacuate_backend(stop_backend,
                                                 held_mutation.instruction_count,
                                                 held_mutation.instructions,
                                                 &status)) {
        peak_detach_controller_restore_patch_records(physical_patch_snapshot);
        if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL) {
            peak_detach_controller_signal_release_or_fatal("signal batch evacuate abort");
        }
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }
        for (size_t i = 0; i < usable_count; i++) {
            if (candidates[i].safe) {
                results[i].status = status;
            }
        }
        goto fail_after_stop_locked;
    }

    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL &&
        !peak_detach_controller_signal_check_contamination(&status)) {
        peak_detach_controller_restore_patch_records(physical_patch_snapshot);
        peak_detach_controller_signal_release_or_fatal(
            "signal batch contamination before mutation");
        peak_detach_controller_note_stop_window_failed();
        if (creation_gate_active) {
            peak_detach_controller_end_thread_creation_gate();
            creation_gate_active = FALSE;
        }
        status = PEAK_DETACH_STATUS_UNSUPPORTED;
        safe_count = 0;
        for (size_t i = 0; i < usable_count; i++) {
            results[i].status = PEAK_DETACH_STATUS_UNSUPPORTED;
            results[i].prepared = FALSE;
            results[i].uses_physical_patch = FALSE;
        }
        goto fail_after_stop_locked;
    }
    /* Permission may let the caller mutate code even with no evacuation.
     * From this point contamination cannot use the unchanged-state refusal. */
    if (stop_backend == PEAK_DETACH_HOLD_BACKEND_SIGNAL)
        signal_forward_effect_started = TRUE;
    held_mutation.instruction_count = 0;
    held_mutation.operation = PEAK_DETACH_OPERATION_DETACH;
    held_mutation.backend = stop_backend;
    held_mutation.active = TRUE;
    peak_signal_policy_push_migration_disabled();

    for (size_t i = 0; i < usable_count; i++) {
        if (candidates[i].safe) {
            results[i].prepared = TRUE;
            results[i].uses_physical_patch =
                candidates[i].uses_physical_patch;
        }
    }

    if (prepared_count_out != NULL) {
        *prepared_count_out = safe_count;
    }
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    /* The stopped cohort can still own a libc allocator lock. Transfer
     * ownership of the buffers to the mutation until its release. */
    held_mutation.patch_snapshot = physical_patch_snapshot;
    held_mutation.batch_workspace = workspace;
    peak_detach_controller_unlock_mutation_guard();
    return TRUE;

fail_all_locked:
    for (size_t i = 0; i < usable_count; i++) {
        if (candidates[i].valid || results[i].status == PEAK_DETACH_STATUS_SAFE) {
            results[i].status = status;
        }
    }
fail_without_stop_locked:
    if (creation_gate_active) {
        peak_detach_controller_end_thread_creation_gate();
        creation_gate_active = FALSE;
    }
    if (status_out != NULL) {
        *status_out = status;
    }
    peak_detach_controller_unlock_mutation_guard();
    free(physical_patch_snapshot);
    free(workspace);
    return FALSE;

fail_after_stop_locked:
    peak_detach_controller_clear_held_mutation();
    goto fail_without_stop_locked;
#endif
}

void
peak_detach_controller_wait_for_mutation_window(void)
{
#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    pid_t tid = (pid_t)syscall(SYS_gettid);
    int published_epoch = 0;
    double wait_started_at = peak_detach_controller_monotonic_second();

    for (;;) {
        int gate_epoch = atomic_load_explicit(&strict_mutation_thread_gate,
                                              memory_order_acquire);
        if (gate_epoch == 0) {
            break;
        }
        if (published_epoch != gate_epoch) {
            if (published_epoch != 0) {
                peak_detach_controller_clear_gate_waiter(tid, published_epoch);
            }
            peak_detach_controller_publish_gate_waiter(tid, gate_epoch);
            published_epoch = gate_epoch;
        }
        if (strict_gate_wait_timeout_s > 0.0 &&
            peak_detach_controller_monotonic_second() - wait_started_at >=
                strict_gate_wait_timeout_s) {
            if (!warned_strict_gate_wait_timeout) {
                warned_strict_gate_wait_timeout = TRUE;
                g_printerr("[peak] Strict detach thread-creation gate waited %.3fs; allowing new thread to start to avoid process hang\n",
                           strict_gate_wait_timeout_s);
            }
            break;
        }
        usleep(100);
    }

    if (published_epoch != 0) {
        peak_detach_controller_clear_gate_waiter(tid, published_epoch);
    }
#endif
}

gboolean
peak_detach_controller_threads_are_held(void)
{
    gboolean active = FALSE;

    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        return FALSE;
    }

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
    peak_detach_controller_lock_mutation_guard();
    active = held_mutation.active;
    peak_detach_controller_unlock_mutation_guard();
#endif

    return active;
}

gboolean
peak_detach_controller_prepare_hook_mutation_batch(const PeakDetachRequest* requests,
    size_t request_count, PeakDetachBatchResult* results, size_t* prepared_count_out,
    PeakDetachStatus* status_out)
{
#if defined(PEAK_ATTACH_RUNTIME) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
    peak_detach_controller_lock_mutation_guard();
    if (held_mutation.active || requests == NULL ||
        !peak_attach_prepare_stages(requests, request_count)) {
        if (prepared_count_out) *prepared_count_out = 0;
        if (results != NULL) {
            for (size_t i = 0; i < request_count; i++) {
                results[i].prepared = FALSE;
                results[i].uses_physical_patch = FALSE;
                results[i].status = PEAK_DETACH_STATUS_ERROR;
            }
        }
        if (status_out) *status_out = PEAK_DETACH_STATUS_ERROR;
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }
#endif
    gboolean result = peak_detach_controller_prepare_hook_mutation_batch_internal(
        requests, request_count, results, prepared_count_out, status_out);
#if defined(PEAK_ATTACH_RUNTIME) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
    if (!result) peak_attach_finish_stages(FALSE);
    peak_detach_controller_unlock_mutation_guard();
#endif
    return result;
}

gboolean
peak_detach_controller_current_mutation_uses_physical_patch(void)
{
    gboolean uses_physical_patch = FALSE;

    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        return FALSE;
    }

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
    peak_detach_controller_lock_mutation_guard();
    uses_physical_patch = held_mutation.active &&
                          held_mutation.uses_physical_patch;
    peak_detach_controller_unlock_mutation_guard();
#endif

    return uses_physical_patch;
}

double
peak_detach_controller_last_stop_window_us(void)
{
    double value = 0.0;

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
    peak_detach_controller_lock_mutation_guard();
    value = last_stop_window_us;
    peak_detach_controller_unlock_mutation_guard();
#endif

    return value;
}

gboolean
peak_detach_controller_accounting_snapshot(
    PeakDetachAccountingSnapshot* out)
{
    unsigned long long sequence_before;
    unsigned long long sequence_after;
    PeakDetachAccountingSnapshot snapshot;

    if (out == NULL) {
        return FALSE;
    }

    /*
     * Publication is serialized by the mutation guard. With every sequence
     * and tuple operation seq_cst, equal even sequence loads bracket a tuple
     * that cannot overlap a publication in the single global SC order.
     */
    for (unsigned int attempt = 0;
         attempt < PEAK_DETACH_ACCOUNTING_SNAPSHOT_MAX_ATTEMPTS;
         attempt++) {
        sequence_before =
            atomic_load_explicit(&peak_detach_accounting_sequence,
                                 memory_order_seq_cst);
        if ((sequence_before & 1U) != 0) {
            continue;
        }

        snapshot.completed_stop_window_count =
            atomic_load_explicit(
                &peak_detach_accounting_completed_stop_window_count,
                memory_order_seq_cst);
        snapshot.failed_stop_window_count =
            atomic_load_explicit(
                &peak_detach_accounting_failed_stop_window_count,
                memory_order_seq_cst);
        snapshot.stop_window_wall_ns =
            atomic_load_explicit(&peak_detach_accounting_stop_window_wall_ns,
                                 memory_order_seq_cst);
        sequence_after =
            atomic_load_explicit(&peak_detach_accounting_sequence,
                                 memory_order_seq_cst);
        if (sequence_before == sequence_after &&
            (sequence_after & 1U) == 0) {
            *out = snapshot;
            return TRUE;
        }
    }

    return FALSE;
}

#if defined(PEAK_ENABLE_TEST_HOOKS) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
void
peak_detach_controller_test_accounting_begin_publish(void)
{
    peak_detach_controller_accounting_begin_publication();
}

void
peak_detach_controller_test_accounting_end_publish(void)
{
    peak_detach_controller_accounting_end_publication();
}

void
peak_detach_controller_test_accounting_update_tuple(
    unsigned long long elapsed_ns,
    gboolean completed)
{
    peak_detach_controller_accounting_add_saturated(
        &peak_detach_accounting_stop_window_wall_ns,
        elapsed_ns);
    peak_detach_controller_accounting_add_saturated(
        completed ? &peak_detach_accounting_completed_stop_window_count :
                    &peak_detach_accounting_failed_stop_window_count,
        1);
}
#endif

#ifdef PEAK_ENABLE_TEST_HOOKS
gboolean
peak_detach_controller_test_replace_helper_env(const char* name,
                                               const char* value)
{
    gboolean replaced = FALSE;
    size_t name_length;

    if (name == NULL || name[0] == '\0' || strchr(name, '=') != NULL ||
        value == NULL) {
        return FALSE;
    }
    name_length = strlen(name);

    peak_detach_controller_lock_mutation_guard();
    if (helper_fd >= 0 || helper_pid > 0 || held_mutation.active ||
        configured_helper_env == NULL) {
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }

    for (size_t i = 0; configured_helper_env[i] != NULL; i++) {
        const char* entry = configured_helper_env[i];

        if (strncmp(entry, name, name_length) != 0 ||
            entry[name_length] != '=') {
            continue;
        }

        size_t replacement_size = name_length + 1 + strlen(value) + 1;
        char* replacement = malloc(replacement_size);
        if (replacement != NULL) {
            (void)snprintf(replacement,
                           replacement_size,
                           "%s=%s",
                           name,
                           value);
            free(configured_helper_env[i]);
            configured_helper_env[i] = replacement;
            replaced = TRUE;
        }
        break;
    }
    peak_detach_controller_unlock_mutation_guard();
    return replaced;
}
#endif

gboolean
peak_detach_controller_finish_hook_mutation(const PeakDetachRequest* request,
                                            PeakDetachStatus* status_out)
{
    if (request != NULL &&
        !peak_detach_controller_operation_is_valid(request->operation)) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        return FALSE;
    }

    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED;
        }
        return TRUE;
    }

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
    peak_detach_controller_lock_mutation_guard();

    if (held_mutation.active) {
        PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;

        gboolean released =
            peak_detach_controller_resume_backend(held_mutation.backend, &status);

        if (!released) {
            peak_detach_controller_note_stop_window_failed();
            peak_detach_controller_mark_helper_fatal("finish", status);
        }

        peak_detach_controller_note_stop_window_finished();
        peak_detach_controller_end_thread_creation_gate();
#ifdef PEAK_ATTACH_RUNTIME
        peak_attach_finish_stages(TRUE);
#endif
        peak_detach_controller_dispose_held_buffers();
        peak_detach_controller_clear_held_mutation();
        peak_signal_policy_pop_migration_disabled();
    }

    peak_detach_controller_unlock_mutation_guard();
#endif
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

gboolean
peak_detach_controller_finish_hook_mutation_batch(PeakDetachStatus* status_out)
{
    return peak_detach_controller_finish_hook_mutation(NULL, status_out);
}

gboolean
peak_detach_controller_shutdown_helper(PeakDetachStatus* status_out)
{
    if (peak_detach_controller_mode() == PEAK_SAFE_DETACH_MODE_COMPATIBILITY) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED;
        }
        return TRUE;
    }

#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_init_atfork_once();
    peak_detach_controller_lock_mutation_guard();

    if (held_mutation.active) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_ERROR;
        }
        peak_detach_controller_unlock_mutation_guard();
        return FALSE;
    }

    if (helper_fd >= 0) {
        PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
        gboolean ok = peak_detach_controller_send_shutdown(TRUE, &status);
        if (!ok) {
            if (!warned_helper_unavailable) {
                warned_helper_unavailable = TRUE;
                g_printerr("[peak] detach helper was unavailable during idle shutdown: %s\n",
                           peak_detach_controller_status_string(status));
            }
            if (status_out != NULL) {
                *status_out = status;
            }
            peak_detach_controller_unlock_mutation_guard();
            return FALSE;
        }
    }

    peak_detach_controller_unlock_mutation_guard();
#endif

    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

void
peak_detach_controller_abort_after_failed_finish(const char* context,
                                                 PeakDetachStatus status)
{
#ifdef PEAK_HAVE_GUM_PEAK_PC_API
    peak_detach_controller_mark_helper_fatal(context, status);
#else
    const char message[] =
        "[peak] fatal safe-detach finish failure; terminating to avoid unpublished Gum hook state\n";

    (void)context;
    (void)status;
    (void)write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(128);
#endif
}

#ifndef PEAK_HAVE_GUM_PEAK_PC_API
void
peak_detach_controller_note_thread_creation_gate_installed(gboolean installed)
{
    (void)installed;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
int
peak_detach_controller_test_thread_creation_gate_epoch(void)
{
    return 0;
}

size_t
peak_detach_controller_test_gate_waiter_count(void)
{
    return 0;
}

int
peak_detach_controller_test_signal_backend_signum(void)
{
    return 0;
}
#endif
#endif
