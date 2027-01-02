#define _GNU_SOURCE
#include "general_listener.h"
#include "malloc_interceptor.h"
#include "internal/general_listener/fork_profile.h"
#include "dlopen_interceptor.h"
#include "internal/target_resolver.h"
#include "internal/exec_raw_syscall.h"
#include "internal/general_listener_internal.h"
#include "internal/general_listener/attach_policy.h"
#include "internal/general_listener/exec_checkpoint_writer.h"
#include "internal/general_listener/heartbeat_detach_policy.h"
#include "internal/general_listener/report_formatter.h"
#include "internal/general_listener/report_maxima.h"
#include "internal/general_listener/report_model.h"
#include "internal/general_listener/report_snapshot.h"
#include "internal/general_listener/runtime_config.h"
#include "internal/general_listener/selector_test_hooks.h"
#include "internal/general_listener/socket_report_transport.h"
#ifdef HAVE_MPI
#include "internal/general_listener/mpi_report_transport.h"
#include "internal/mpi_active_clock.h"
#include "internal/mpi_epoch_policy.h"
#include "internal/mpi_active_clock_sampling.h"
#endif
#include "internal/mpi_active_clock_policy.h"
#include "internal/jit_provider.h"
#include "internal/gum_module_mutation.h"
#include "internal/unsafe_gum_prologue.h"
#include "detach_controller.h"
#include "logging.h"
#include "utils/env_parser.h"
#include "utils/target_selector_syntax.h"
#include "pthread_listener.h"

/* Late attach stages Gum allocation/metadata before holding peer threads.
 * The preload path retains its existing platform-specific lifecycle. */
static gboolean
peak_general_listener_initial_mutation_is_staged(void)
{
#if defined(PEAK_HAVE_GUM_DARWIN_PATCH_API) || defined(PEAK_ATTACH_RUNTIME)
    return peak_detach_controller_current_mutation_uses_physical_patch();
#else
    return FALSE;
#endif
}

#if defined(__APPLE__) || defined(PEAK_ATTACH_RUNTIME)
#include <dlfcn.h>
#endif
#include <errno.h>
#include <float.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/futex.h>
#endif

#if defined(__linux__) && defined(SYS_futex) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define PEAK_GENERAL_CONTROLLER_RAW_FUTEX 1
#else
#define PEAK_GENERAL_CONTROLLER_RAW_FUTEX 0
#endif

#if defined(__GNUC__) || defined(__clang__)
extern int peak_exec_checkpoint_enabled_at_startup(void) __attribute__((weak));
#endif

#undef g_printerr
#define g_printerr(...) peak_log_warn(__VA_ARGS__)

#define PEAK_HEARTBEAT_MIN_OBSERVATION_US 10000U
#define PEAK_GLOBAL_DETACH_MIN_CALLS 2U

#define PEAK_SIG_STOP (SIGRTMIN + 0)
#define PEAK_SIG_CONT (SIGRTMIN + 1)
#define PEAK_CONTROLLER_MAX_PENDING_AGE_MS_ENV "PEAK_CONTROLLER_MAX_PENDING_AGE_MS"
#define PEAK_CONTROLLER_MAX_RETRY_COUNT_ENV "PEAK_CONTROLLER_MAX_RETRY_COUNT"
#define PEAK_REATTACH_COOLDOWN_MS_ENV "PEAK_REATTACH_COOLDOWN_MS"

#define PEAK_CALLBACK_HOOK_STATE_MASK 0x0fULL
#define PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT 0x10ULL
#define PEAK_CALLBACK_INITIAL_DETACH_COUNT_CROSSING_BIT 0x20ULL
#define PEAK_CALLBACK_HOOK_CONTROL_LOW_MASK \
    (PEAK_CALLBACK_HOOK_STATE_MASK | \
     PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT | \
     PEAK_CALLBACK_INITIAL_DETACH_COUNT_CROSSING_BIT)
#define PEAK_CALLBACK_HOOK_GENERATION_INCREMENT 0x40ULL

_Static_assert(PEAK_HOOK_SHUTDOWN <= PEAK_CALLBACK_HOOK_STATE_MASK,
               "callback hook state must fit in its packed control word");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2,
               "callback hook control must always be lock-free");

PEAK_API GumInterceptor* interceptor;
PEAK_API GumInvocationListener** array_listener;
static gboolean* array_listener_detached;
static gboolean* array_listener_reattached;
static gboolean* array_listener_revisited;
static gboolean* array_listener_gum_detached;
static gboolean* array_listener_gum_detach_flushed;
#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic gulong peak_general_listener_test_startup_selector_batch_count = 0;
#endif
static double* peak_hook_last_detach_time;
static PeakHookState* peak_hook_states;
/* Stable scalar publication for the public hook-state reader.  Chunks are
 * retained for the lifetime of the loaded image and reused across attach
 * cycles; the controller-owned array above may still move during expansion. */
#define PEAK_HOOK_STATUS_CHUNK_SIZE 64
typedef struct PeakHookStatusChunk {
    struct PeakHookStatusChunk* next;
    size_t base;
    _Atomic int states[PEAK_HOOK_STATUS_CHUNK_SIZE];
} PeakHookStatusChunk;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
               "hook status cells must always be lock-free");
_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2,
               "hook status root must always be lock-free");
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2 &&
                   sizeof(size_t) <= sizeof(unsigned long long),
               "published hook count must always be lock-free");
static _Atomic(PeakHookStatusChunk*) peak_hook_status_root = NULL;
static _Atomic unsigned long long peak_hook_status_published_count = 0;
static size_t peak_hook_status_capacity = 0;
#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_hook_status_test_fail_after = -1;
static _Atomic int peak_hook_status_test_pause_stage = 0;
static _Atomic int peak_hook_status_test_paused = 0;
static _Atomic int peak_hook_status_test_resume = 0;
static size_t peak_hook_status_test_allocations = 0;
static size_t peak_hook_status_test_live_chunks = 0;
#endif

static PeakHookStatusChunk*
peak_hook_status_chunk_for(size_t hook_id, PeakHookStatusChunk* chunk)
{
    while (chunk != NULL) {
        if (hook_id >= chunk->base &&
            hook_id - chunk->base < PEAK_HOOK_STATUS_CHUNK_SIZE) {
            return chunk;
        }
        chunk = chunk->next;
    }
    return NULL;
}

/* Called only by the serialized lifecycle writer, before publishing count. */
static gboolean peak_hook_status_reserve(size_t count)
{
    if (count > SIZE_MAX - (PEAK_HOOK_STATUS_CHUNK_SIZE - 1)) {
        return FALSE;
    }
    PeakHookStatusChunk* old_root = atomic_load_explicit(
        &peak_hook_status_root, memory_order_relaxed);
    PeakHookStatusChunk* new_root = old_root;
    size_t new_capacity = peak_hook_status_capacity;
    while (new_capacity < count) {
        PeakHookStatusChunk* chunk = NULL;
#ifdef PEAK_ENABLE_TEST_HOOKS
        int fail_after = atomic_load_explicit(&peak_hook_status_test_fail_after,
                                              memory_order_relaxed);
        if (fail_after > 0) {
            atomic_store_explicit(&peak_hook_status_test_fail_after,
                                  fail_after - 1,
                                  memory_order_relaxed);
        }
        if (fail_after != 0) {
            chunk = calloc(1, sizeof(*chunk));
        }
#else
        chunk = calloc(1, sizeof(*chunk));
#endif
        if (chunk == NULL) {
            while (new_root != old_root) {
                PeakHookStatusChunk* next = new_root->next;
                free(new_root);
#ifdef PEAK_ENABLE_TEST_HOOKS
                peak_hook_status_test_live_chunks--;
#endif
                new_root = next;
            }
            return FALSE;
        }
#ifdef PEAK_ENABLE_TEST_HOOKS
        peak_hook_status_test_allocations++;
        peak_hook_status_test_live_chunks++;
#endif
        chunk->base = new_capacity;
        for (size_t i = 0; i < PEAK_HOOK_STATUS_CHUNK_SIZE; i++) {
            atomic_init(&chunk->states[i], PEAK_HOOK_UNRESOLVED);
        }
        chunk->next = new_root;
        new_root = chunk;
        new_capacity += PEAK_HOOK_STATUS_CHUNK_SIZE;
    }
    atomic_store_explicit(&peak_hook_status_root, new_root, memory_order_release);
    peak_hook_status_capacity = new_capacity;
    return TRUE;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
/* Mirror-only protocol probes. Callers serialize mutation with the controller
 * test lock and restore the real published count before leaving the process. */
PEAK_API void peak_general_listener_test_status_fail_after(int allocations)
{
    atomic_store(&peak_hook_status_test_fail_after, allocations);
}

PEAK_API gboolean peak_general_listener_test_status_reserve(size_t count)
{
    return peak_hook_status_reserve(count);
}

PEAK_API size_t peak_general_listener_test_status_capacity(void)
{
    return peak_hook_status_capacity;
}

PEAK_API size_t peak_general_listener_test_status_allocations(void)
{
    return peak_hook_status_test_allocations;
}

PEAK_API size_t peak_general_listener_test_status_live_chunks(void)
{
    return peak_hook_status_test_live_chunks;
}

PEAK_API size_t peak_general_listener_test_status_chunk_bytes(void)
{
    return sizeof(PeakHookStatusChunk);
}

PEAK_API void peak_general_listener_test_status_publish_count(size_t count)
{
    atomic_store_explicit(&peak_hook_status_published_count,
                          count,
                          memory_order_release);
}

PEAK_API void peak_general_listener_test_status_pause(int stage)
{
    atomic_store(&peak_hook_status_test_paused, 0);
    atomic_store(&peak_hook_status_test_resume, 0);
    atomic_store(&peak_hook_status_test_pause_stage, stage);
}

PEAK_API int peak_general_listener_test_status_paused(void)
{
    return atomic_load(&peak_hook_status_test_paused);
}

PEAK_API void peak_general_listener_test_status_resume(void)
{
    atomic_store(&peak_hook_status_test_resume, 1);
    atomic_store(&peak_hook_status_test_pause_stage, 0);
}

static void peak_hook_status_test_pause_if(int stage)
{
    if (atomic_load(&peak_hook_status_test_pause_stage) != stage) {
        return;
    }
    atomic_store(&peak_hook_status_test_paused, stage);
    while (!atomic_load(&peak_hook_status_test_resume)) {
        sched_yield();
    }
}
#endif

static void peak_hook_status_reset_prefix(size_t count)
{
    PeakHookStatusChunk* chunk = atomic_load_explicit(
        &peak_hook_status_root, memory_order_relaxed);
    while (chunk != NULL) {
        if (chunk->base < count) {
            size_t limit = count - chunk->base;
            if (limit > PEAK_HOOK_STATUS_CHUNK_SIZE) {
                limit = PEAK_HOOK_STATUS_CHUNK_SIZE;
            }
            for (size_t i = 0; i < limit; i++) {
                atomic_store_explicit(&chunk->states[i],
                                      PEAK_HOOK_UNRESOLVED,
                                      memory_order_release);
            }
        }
        chunk = chunk->next;
    }
}

static void peak_hook_status_store(size_t hook_id, PeakHookState state)
{
    PeakHookStatusChunk* chunk = peak_hook_status_chunk_for(
        hook_id,
        atomic_load_explicit(&peak_hook_status_root, memory_order_relaxed));
    if (chunk == NULL) {
        g_error("hook status cell missing for hook %lu", (unsigned long)hook_id);
    }
    atomic_store_explicit(&chunk->states[hook_id - chunk->base],
                          state,
                          memory_order_release);
}
#ifdef PEAK_ENABLE_TEST_HOOKS
PEAK_API void peak_general_listener_test_status_reset_prefix(size_t count)
{
    peak_hook_status_reset_prefix(count);
}

PEAK_API void peak_general_listener_test_status_store(size_t hook_id,
                                                       PeakHookState state)
{
    peak_hook_status_store(hook_id, state);
}
#endif
static double* peak_hook_next_retry_time;
static double* peak_hook_pending_observed_time;
typedef enum {
    PEAK_HOOK_REQUEST_SOURCE_NONE = 0,
    PEAK_HOOK_REQUEST_SOURCE_API,
    PEAK_HOOK_REQUEST_SOURCE_DETACH_COUNT,
    PEAK_HOOK_REQUEST_SOURCE_PER_TARGET_HEARTBEAT,
    PEAK_HOOK_REQUEST_SOURCE_GLOBAL_HEARTBEAT
} PeakHookRequestSource;
static PeakHookRequestSource* peak_hook_pending_request_source;
static gulong* peak_hook_pending_request_calls;
static double* peak_hook_pending_request_ratio;
static double* peak_hook_pending_request_global_overhead;
static double* peak_hook_pending_request_total_time;
static double* peak_hook_pending_request_rate;
static double* peak_hook_detach_profile_seconds;
static gulong* peak_hook_reattach_request_calls;
static gboolean* peak_hook_reattach_request_calls_valid;
static gulong* peak_hook_cached_sample_calls;
static double* peak_hook_cached_sample_profile_seconds;
static gboolean* peak_hook_cached_sample_valid;
static unsigned int* peak_hook_retry_count;
static PeakDetachStatus* peak_hook_last_retry_status;
static const char*
peak_hook_request_source_string(PeakHookRequestSource source);
static gboolean
peak_general_listener_refresh_hook_sample_cache_unlocked(
    size_t hook_id,
    size_t slot_limit,
    gulong* calls_out,
    double* profile_seconds_out);
static gboolean
peak_general_listener_try_hook_sample_cache_unlocked(
    size_t hook_id,
    gulong* calls_out,
    double* profile_seconds_out);
static _Atomic unsigned long long peak_general_listener_runtime_start_ns = 0;
static _Atomic unsigned long long
    peak_general_listener_heartbeat_control_baseline_ns = 0;
static _Atomic unsigned long long
    peak_general_listener_heartbeat_control_baseline_count = 0;
static _Atomic unsigned long long
    peak_general_listener_heartbeat_control_baseline_failed_count = 0;
static _Atomic gboolean
    peak_general_listener_heartbeat_control_baseline_valid = FALSE;
static _Atomic unsigned long long
    peak_general_listener_heartbeat_management_cpu_ns = 0;
static double peak_general_listener_final_heartbeat_overhead_seconds = 0.0;
typedef struct {
    gboolean valid;
    gboolean accounting_valid;
    unsigned int local_ranks;
    uint64_t stop_window_count;
    uint64_t failed_stop_window_count;
    double elapsed_seconds;
    double profile_seconds;
    double control_seconds;
    double management_seconds;
    double control_risk_seconds;
    double profile_control_risk_seconds;
    double profile_ratio;
    double control_ratio;
    double profile_control_risk_ratio;
    double control_risk_ratio;
    double management_ratio;
    double ratio;
} PeakFinalReportSnapshot;
static PeakFinalReportSnapshot peak_general_listener_final_report_snapshot;
extern gboolean* peak_need_detach;
extern gboolean* peak_detached;
extern gdouble* heartbeat_overhead;
extern unsigned int check_interval;
PEAK_API gpointer* hook_address = NULL;
static uint64_t* peak_hook_provider_generation = NULL;
static double peak_general_overhead;
extern size_t peak_hook_address_count;
extern char** peak_hook_strings;
char** peak_demangled_strings;
extern gboolean peak_truncate_function_name;
extern gulong peak_max_num_threads;
extern double peak_main_time;
extern float peak_detach_cost;
extern float target_profile_ratio;
extern float global_target_ratio;
extern float peak_global_reattach_factor;
extern float peak_global_detach_factor;
extern bool enable_per_target_heartbeat;
extern bool enable_global_heartbeat;
extern bool enable_reattach;
extern unsigned long long sig_cont_wait_interval;
extern unsigned long long sig_stop_ack_wait_interval;
extern unsigned int heartbeat_time;
static gulong peak_detach_count = G_MAXULONG;
static gboolean peak_detach_count_overridden = FALSE;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef PEAK_HAVE_FORK_PROFILE
static double fork_start_time;
/* The heartbeat publishes under the existing listener lock held at fork.
 * Only the child sets its debit, before starting its own heartbeat. */
static double last_heartbeat_cost;
static double fork_budget_debit;
#endif
_Atomic gboolean heartbeat_running = true;
static pthread_t general_controller_thread;
static pthread_mutex_t general_controller_wake_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int general_controller_wake_sequence = 0;
static gboolean general_controller_running = FALSE;
static gboolean general_controller_thread_started = FALSE;
static pthread_t general_controller_owner_thread;
static _Atomic gboolean general_controller_owner_known = FALSE;
static const double peak_general_overhead_floor = 1e-9;
static pthread_mutex_t detach_trace_mutex = PTHREAD_MUTEX_INITIALIZER;
static const double peak_controller_retry_base_delay = 0.001;
static const double peak_controller_retry_max_delay = 0.050;
static const unsigned int peak_controller_default_max_retry_count = 300;
static const double peak_controller_default_max_pending_age_s = 30.0;
static const unsigned int peak_controller_shutdown_drain_ms = 1000;
static _Atomic gboolean peak_general_callbacks_suspended = FALSE;
static _Atomic gboolean peak_general_mpi_finalize_requested = FALSE;
static _Atomic uint64_t peak_general_listener_dropped_calls = 0;
static _Atomic uint64_t peak_general_listener_dropped_threads = 0;
static const unsigned int peak_reattach_default_cooldown_ms = 60000;
static size_t peak_general_controller_batch_cursor = 0;
static unsigned int peak_general_controller_next_batch_id = 1;
static gsize peak_controller_retry_limits_initialized = 0;
static gsize peak_reattach_policy_initialized = 0;
static gsize peak_controller_shutdown_policy_initialized = 0;
static unsigned int peak_controller_max_retry_count = 300;
static double peak_controller_max_pending_age_s = 30.0;
static double peak_reattach_cooldown_s = 60.0;
static gboolean peak_use_short_reattach_retry;
static PeakEnvWarningState peak_reattach_cooldown_warning_emitted;
static PeakEnvWarningState peak_controller_pending_age_warning_emitted;
static PeakEnvWarningState peak_controller_retry_count_warning_emitted;
static unsigned int peak_controller_configured_shutdown_drain_ms = 1000;
static gsize peak_controller_trace_config_initialized = 0;
static gchar* peak_controller_trace_path = NULL;
static gboolean peak_controller_trace_enabled = FALSE;
static size_t peak_startup_pending_target_count;
#define PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES 64U

/*
 * The lifecycle implementation remains in this translation unit because its
 * private declarations, static state, macros, and ordering form one contract.
 * Policy, formatting, serialization, and transport code that does not require
 * this shared state lives in independently compiled modules. See
 * general_listener/README.md.
 */
/* Configuration and controller declarations. */
static void
peak_general_listener_init_reattach_policy_once(void)
{
    PeakEnvUnsignedSchema schema = {
        PEAK_REATTACH_COOLDOWN_MS_ENV, "milliseconds",
        peak_reattach_default_cooldown_ms, 0, UINT_MAX, true,
        &peak_reattach_cooldown_warning_emitted, false,
    };
    unsigned int cooldown_ms =
        (unsigned int)peak_parse_env_unsigned(&schema);
    peak_reattach_cooldown_s = (double)cooldown_ms / 1000.0;
    peak_use_short_reattach_retry =
        cooldown_ms > 0 && cooldown_ms < peak_reattach_default_cooldown_ms &&
        g_getenv("PEAK_HIBERNATION_CYCLE") == NULL;
}

static void
peak_general_listener_init_reattach_policy(void)
{
    if (g_once_init_enter(&peak_reattach_policy_initialized)) {
        peak_general_listener_init_reattach_policy_once();
        g_once_init_leave(&peak_reattach_policy_initialized, 1);
    }
}

gboolean
peak_general_listener_needs_dynamic_attach(void)
{
    return peak_startup_pending_target_count != 0;
}

#ifdef PEAK_ATTACH_RUNTIME
size_t
peak_general_listener_startup_pending_target_count(void)
{
    return peak_startup_pending_target_count;
}
#endif

typedef struct {
    size_t hook_id;
    GumInvocationListener* listener;
    PeakDetachOperation operation;
    PeakGumTargetAttachPlan attach_plan;
    PeakHookState stable_state;
    unsigned int retry_count;
    PeakDetachStatus last_retry_status;
    double pending_age_s;
} PeakGeneralBatchCandidate;

typedef enum {
    PEAK_GENERAL_SHUTDOWN_FAILURE_NONE = 0,
    PEAK_GENERAL_SHUTDOWN_FAILURE_PREPARE,
    PEAK_GENERAL_SHUTDOWN_FAILURE_SNAPSHOT_UNSAFE,
    PEAK_GENERAL_SHUTDOWN_FAILURE_PAUSE_FAILED
} PeakGeneralShutdownFailureBucket;

typedef struct {
    PeakGeneralShutdownFailureBucket bucket;
    PeakDetachStatus status;
} PeakGeneralShutdownFailure;

static double peak_general_controller_pending_age_for_trace_unlocked(size_t hook_id,
                                                                     double now);

static void
peak_general_controller_init_shutdown_policy_once(void)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    const char* value = g_getenv("PEAK_TEST_CONTROLLER_SHUTDOWN_DRAIN_MS");

    if (value != NULL && value[0] != '\0') {
        char* end = NULL;
        unsigned long parsed = strtoul(value, &end, 10);

        if (end != value && *end == '\0' && parsed <= G_MAXUINT) {
            peak_controller_configured_shutdown_drain_ms =
                (unsigned int)parsed;
        }
    }
#endif
}

static void
peak_general_controller_init_shutdown_policy(void)
{
    if (g_once_init_enter(&peak_controller_shutdown_policy_initialized)) {
        peak_controller_configured_shutdown_drain_ms =
            peak_controller_shutdown_drain_ms;
        peak_general_controller_init_shutdown_policy_once();
        g_once_init_leave(&peak_controller_shutdown_policy_initialized, 1);
    }
}

static unsigned int
peak_general_controller_shutdown_drain_ms(void)
{
    return peak_controller_configured_shutdown_drain_ms;
}

static void
peak_general_shutdown_failure_note(PeakGeneralShutdownFailure* failure,
                                   PeakGeneralShutdownFailureBucket bucket,
                                   PeakDetachStatus status)
{
    if (failure == NULL) {
        return;
    }

    failure->bucket = bucket;
    failure->status = status;
}

static const char*
peak_general_shutdown_failure_bucket_string(
    const PeakGeneralShutdownFailure* failure)
{
    if (failure == NULL) {
        return "unknown";
    }

    switch (failure->bucket) {
        case PEAK_GENERAL_SHUTDOWN_FAILURE_PREPARE:
            return "prepare-exhausted";
        case PEAK_GENERAL_SHUTDOWN_FAILURE_SNAPSHOT_UNSAFE:
            return "snapshot-unsafe";
        case PEAK_GENERAL_SHUTDOWN_FAILURE_PAUSE_FAILED:
            return "pause-failed";
        case PEAK_GENERAL_SHUTDOWN_FAILURE_NONE:
        default:
            return "unknown";
    }
}

void peak_general_listener_controller_lock(void)
{
    pthread_mutex_lock(&lock);
}

void peak_general_listener_controller_unlock(void)
{
    pthread_mutex_unlock(&lock);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
PEAK_API void peak_general_listener_test_controller_lock(void)
{
    peak_general_listener_controller_lock();
}

PEAK_API void peak_general_listener_test_controller_unlock(void)
{
    peak_general_listener_controller_unlock();
}
#endif

#if PEAK_GENERAL_CONTROLLER_RAW_FUTEX
/*
 * Linux futexes compare the first 32 bits at the supplied address.  This is
 * the same supported C11/compiler ABI contract used by detach_controller.c.
 */
_Static_assert(sizeof(general_controller_wake_sequence) == sizeof(int),
               "controller wake futex word must match int storage");
_Static_assert(sizeof(int) * CHAR_BIT == 32,
               "controller wake futex word must be exactly 32 bits");
_Static_assert(_Alignof(_Atomic int) == _Alignof(int),
               "controller wake futex word must retain int alignment");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
               "controller wake futex word must be always lock-free");

static int*
peak_general_listener_controller_wake_futex_word(void)
{
    return (int*)(void*)&general_controller_wake_sequence;
}
#endif

void
peak_general_listener_controller_wake(void)
{
    atomic_fetch_add_explicit(&general_controller_wake_sequence,
                              1,
                              memory_order_release);
#if PEAK_GENERAL_CONTROLLER_RAW_FUTEX
    int saved_errno = errno;
    (void)peak_exec_raw_syscall6(
        (long)SYS_futex,
        (long)peak_general_listener_controller_wake_futex_word(),
        (long)(FUTEX_WAKE | FUTEX_PRIVATE_FLAG),
        1L,
        0L,
        0L,
        0L);
    errno = saved_errno;
#endif
}

static void
peak_general_listener_controller_wait(int expected_wake_sequence)
{
    const struct timespec timeout = {
        .tv_sec = 0,
        .tv_nsec = 10000000L,
    };

#if PEAK_GENERAL_CONTROLLER_RAW_FUTEX
    int saved_errno = errno;
    (void)peak_exec_raw_syscall6(
        (long)SYS_futex,
        (long)peak_general_listener_controller_wake_futex_word(),
        (long)(FUTEX_WAIT | FUTEX_PRIVATE_FLAG),
        (long)expected_wake_sequence,
        (long)&timeout,
        0L,
        0L);
    errno = saved_errno;
#else
    (void)expected_wake_sequence;
    (void)nanosleep(&timeout, NULL);
#endif
}

/* Runtime and controller accounting. */
#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_test_report_array_allocation_remaining = INT_MIN;

static gboolean
peak_general_listener_test_fail_report_array_allocation(void)
{
    int remaining = atomic_load_explicit(
        &peak_test_report_array_allocation_remaining, memory_order_acquire);

    if (remaining == INT_MIN) {
        const char* configured = g_getenv(
            "PEAK_TEST_FAIL_REPORT_ARRAY_ALLOCATION_AFTER");
        char* end = NULL;
        long parsed = configured != NULL ? strtol(configured, &end, 10) : -1;

        if (configured == NULL || end == configured || *end != '\0' ||
            parsed < 0 || parsed > INT_MAX) {
            parsed = -1;
        }
        atomic_store_explicit(&peak_test_report_array_allocation_remaining,
                              (int)parsed,
                              memory_order_release);
        remaining = (int)parsed;
    }
    while (remaining >= 0) {
        if (remaining == 0) {
            return TRUE;
        }
        if (atomic_compare_exchange_weak_explicit(
                &peak_test_report_array_allocation_remaining,
                &remaining,
                remaining - 1,
                memory_order_acq_rel,
                memory_order_acquire)) {
            return FALSE;
        }
    }
    return FALSE;
}
#endif

static void*
peak_general_listener_try_report_array(size_t count, size_t element_size)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    if (peak_general_listener_test_fail_report_array_allocation()) {
        return NULL;
    }
#endif
    return g_try_malloc0_n(count, element_size);
}

static gboolean
peak_env_truthy_general(const char* value)
{
    return value != NULL &&
           (g_ascii_strcasecmp(value, "1") == 0 ||
            g_ascii_strcasecmp(value, "true") == 0 ||
            g_ascii_strcasecmp(value, "yes") == 0 ||
            g_ascii_strcasecmp(value, "on") == 0);
}

static unsigned int
peak_general_controller_parse_uint_env(const char* name,
                                       const char* unit,
                                       unsigned int default_value,
                                       PeakEnvWarningState* warning_emitted)
{
    PeakEnvUnsignedSchema schema = {
        name, unit, default_value, 0, G_MAXUINT, true, warning_emitted, false,
    };

    return (unsigned int)peak_parse_env_unsigned(&schema);
}

static void
peak_general_controller_init_retry_limits_once(void)
{
    unsigned int max_pending_age_ms =
        peak_general_controller_parse_uint_env(
            PEAK_CONTROLLER_MAX_PENDING_AGE_MS_ENV,
            "milliseconds",
            (unsigned int)(peak_controller_default_max_pending_age_s * 1000.0),
            &peak_controller_pending_age_warning_emitted);

    peak_controller_max_pending_age_s =
        max_pending_age_ms == 0 ? 0.0 : (double)max_pending_age_ms / 1000.0;
    peak_controller_max_retry_count =
        peak_general_controller_parse_uint_env(
            PEAK_CONTROLLER_MAX_RETRY_COUNT_ENV,
            "retries",
            peak_controller_default_max_retry_count,
            &peak_controller_retry_count_warning_emitted);
}

static void
peak_general_controller_init_retry_limits(void)
{
    if (g_once_init_enter(&peak_controller_retry_limits_initialized)) {
        peak_general_controller_init_retry_limits_once();
        g_once_init_leave(&peak_controller_retry_limits_initialized, 1);
    }
}

static void
peak_general_controller_init_trace_config_once(void)
{
    const char* path = g_getenv("PEAK_DETACH_TRACE_PATH");

    if (path != NULL && path[0] != '\0') {
        peak_controller_trace_path = g_strdup(path);
        peak_controller_trace_enabled = TRUE;
    }
    peak_detach_controller_configure_trace_diagnostics(
        peak_controller_trace_enabled);
}

static void
peak_general_controller_init_trace_config(void)
{
    if (g_once_init_enter(&peak_controller_trace_config_initialized)) {
        peak_general_controller_init_trace_config_once();
        g_once_init_leave(&peak_controller_trace_config_initialized, 1);
    }
}

static gboolean
peak_general_controller_trace_enabled(void)
{
    return peak_controller_trace_enabled;
}

static unsigned long long
peak_general_listener_seconds_to_ns(double seconds)
{
    if (seconds <= 0.0) {
        return 0;
    }
    if (seconds >= (double)ULLONG_MAX / 1e9) {
        return ULLONG_MAX;
    }
    return (unsigned long long)(seconds * 1e9 + 0.5);
}

static unsigned long long
peak_general_listener_timespec_to_ns_saturating(const struct timespec* value)
{
    unsigned long long seconds;
    unsigned long long nanoseconds;

    if (value == NULL || value->tv_sec < 0 || value->tv_nsec < 0) {
        return 0;
    }
    seconds = (unsigned long long)value->tv_sec;
    nanoseconds = (unsigned long long)value->tv_nsec;
    if (seconds > ULLONG_MAX / 1000000000ULL) {
        return ULLONG_MAX;
    }
    seconds *= 1000000000ULL;
    if (nanoseconds > ULLONG_MAX - seconds) {
        return ULLONG_MAX;
    }
    return seconds + nanoseconds;
}

static gboolean
peak_general_listener_thread_cpu_ns(unsigned long long* out)
{
    struct timespec value;

    if (out == NULL || clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0) {
        return FALSE;
    }
    *out = peak_general_listener_timespec_to_ns_saturating(&value);
    return TRUE;
}

static unsigned long long
peak_general_listener_monotonic_delta_ns(unsigned long long current,
                                         unsigned long long previous)
{
    return current >= previous ? current - previous : 0;
}

static void
peak_general_listener_management_cpu_add_saturating(
    unsigned long long delta_ns)
{
    unsigned long long observed = atomic_load_explicit(
        &peak_general_listener_heartbeat_management_cpu_ns,
        memory_order_relaxed);

    while (delta_ns != 0 && observed != ULLONG_MAX) {
        unsigned long long updated =
            delta_ns > ULLONG_MAX - observed
                ? ULLONG_MAX
                : observed + delta_ns;
        if (atomic_compare_exchange_weak_explicit(
                &peak_general_listener_heartbeat_management_cpu_ns,
                &observed,
                updated,
                memory_order_relaxed,
                memory_order_relaxed)) {
            break;
        }
    }
}

static void
peak_general_listener_management_cpu_checkpoint(
    unsigned long long* previous_ns,
    gboolean* previous_valid)
{
    unsigned long long current_ns;

    if (previous_ns == NULL || previous_valid == NULL ||
        !peak_general_listener_thread_cpu_ns(&current_ns)) {
        return;
    }
    if (*previous_valid) {
        peak_general_listener_management_cpu_add_saturating(
            peak_general_listener_monotonic_delta_ns(current_ns,
                                                     *previous_ns));
    }
    *previous_ns = current_ns;
    *previous_valid = TRUE;
}

static double
peak_general_listener_management_cpu_seconds(void)
{
    return (double)atomic_load_explicit(
               &peak_general_listener_heartbeat_management_cpu_ns,
               memory_order_relaxed) /
           1e9;
}

static double
peak_general_listener_elapsed_at(double now)
{
    unsigned long long start_ns =
        atomic_load_explicit(&peak_general_listener_runtime_start_ns,
                             memory_order_relaxed);
    double start_time = (double)start_ns / 1e9;

    if (start_time <= 0.0) {
        start_time = peak_main_time;
    }

    if (start_time > 0.0 && now > start_time) {
        return now - start_time;
    }
    if (peak_main_time > 0.0 && peak_main_time < 3600.0) {
        return peak_main_time;
    }
    return 1e-12;
}

static uint64_t
peak_general_listener_count_since_baseline(uint64_t count,
                                           const _Atomic unsigned long long* baseline)
{
    uint64_t baseline_count;

    if (baseline == NULL) {
        return 0;
    }
    baseline_count =
        atomic_load_explicit(baseline, memory_order_relaxed);
    if (baseline_count == 0) {
        return count;
    }
    return count > baseline_count ? count - baseline_count : 0;
}

static uint64_t
peak_general_listener_control_window_count_since_heartbeat(
    const PeakDetachAccountingSnapshot* accounting)
{
    if (accounting == NULL) {
        return 0;
    }
    return peak_general_listener_count_since_baseline(
        accounting->completed_stop_window_count,
        &peak_general_listener_heartbeat_control_baseline_count);
}

static uint64_t
peak_general_listener_failed_window_count_since_heartbeat(
    const PeakDetachAccountingSnapshot* accounting)
{
    if (accounting == NULL) {
        return 0;
    }
    return peak_general_listener_count_since_baseline(
        accounting->failed_stop_window_count,
        &peak_general_listener_heartbeat_control_baseline_failed_count);
}

static uint64_t
peak_general_listener_control_wall_ns_since_heartbeat(
    const PeakDetachAccountingSnapshot* accounting)
{
    if (accounting == NULL) {
        return 0;
    }
    return peak_general_listener_count_since_baseline(
        accounting->stop_window_wall_ns,
        &peak_general_listener_heartbeat_control_baseline_ns);
}

static gboolean
peak_general_listener_accounting_snapshot_is_finite(
    const PeakDetachAccountingSnapshot* accounting)
{
    return accounting != NULL &&
           accounting->completed_stop_window_count != UINT64_MAX &&
           accounting->failed_stop_window_count != UINT64_MAX &&
           accounting->stop_window_wall_ns != UINT64_MAX;
}

static PeakDetachAccountingSnapshot
peak_general_listener_zero_accounting_snapshot(void)
{
    PeakDetachAccountingSnapshot accounting = {
        .completed_stop_window_count = 0,
        .failed_stop_window_count = 0,
        .stop_window_wall_ns = 0
    };

    return accounting;
}

static gboolean
peak_general_listener_accounting_snapshot(PeakDetachAccountingSnapshot* out)
{
    PeakDetachAccountingSnapshot candidate =
        peak_general_listener_zero_accounting_snapshot();

    if (out == NULL) {
        return FALSE;
    }

    if (!peak_detach_controller_accounting_snapshot(&candidate) ||
        !peak_general_listener_accounting_snapshot_is_finite(&candidate)) {
        *out = peak_general_listener_zero_accounting_snapshot();
        return FALSE;
    }

    *out = candidate;
    return TRUE;
}

static gboolean
peak_general_listener_runtime_accounting_snapshot(
    PeakDetachAccountingSnapshot* out)
{
    gboolean current_valid =
        peak_general_listener_accounting_snapshot(out);
    gboolean baseline_valid = atomic_load_explicit(
        &peak_general_listener_heartbeat_control_baseline_valid,
        memory_order_acquire);

    if (!current_valid || !baseline_valid) {
        if (out != NULL) {
            *out = peak_general_listener_zero_accounting_snapshot();
        }
        return FALSE;
    }

    return TRUE;
}

static void
peak_general_listener_reset_final_report_snapshot(void)
{
    memset(&peak_general_listener_final_report_snapshot,
           0,
           sizeof(peak_general_listener_final_report_snapshot));
}

void
peak_general_listener_note_runtime_start(double start_time)
{
    PeakDetachAccountingSnapshot accounting_baseline =
        peak_general_listener_zero_accounting_snapshot();
    gboolean baseline_valid;

    peak_general_listener_reset_final_report_snapshot();
    baseline_valid =
        peak_general_listener_accounting_snapshot(&accounting_baseline);
    atomic_store_explicit(&peak_general_listener_runtime_start_ns,
                          peak_general_listener_seconds_to_ns(start_time),
                          memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_ns,
        accounting_baseline.stop_window_wall_ns,
        memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_count,
        accounting_baseline.completed_stop_window_count,
        memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_failed_count,
        accounting_baseline.failed_stop_window_count,
        memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_valid,
        baseline_valid,
        memory_order_release);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_management_cpu_ns,
        0,
        memory_order_relaxed);
}

static FILE*
peak_general_controller_trace_open(void)
{
    const char* path = peak_controller_trace_path;
    if (path == NULL || path[0] == '\0') {
        return NULL;
    }

    pthread_mutex_lock(&detach_trace_mutex);
    FILE* fp = fopen(path, "a");
    if (fp == NULL) {
        pthread_mutex_unlock(&detach_trace_mutex);
    }
    return fp;
}

static void
peak_general_controller_trace_close(FILE* fp)
{
    if (fp != NULL) {
        fclose(fp);
        pthread_mutex_unlock(&detach_trace_mutex);
    }
}

static void
peak_general_controller_trace_mutation_row(FILE* fp,
                                           size_t hook_id,
                                           PeakDetachOperation operation,
                                           const char* result,
                                           gboolean physical,
                                           PeakDetachStatus status,
                                           unsigned int retry_count,
                                           double pending_age_s,
                                           unsigned int batch_size,
                                           double stop_window_us,
                                           unsigned int batch_id,
                                           PeakDetachStatus last_retry_status,
                                           const char* failure_reason_override)
{
    if (fp == NULL) {
        return;
    }

    const PeakDetachFailureDetail* failure_detail = failure_reason_override == NULL
        ? peak_detach_controller_last_failure_detail() : NULL;
    const char* failure_reason = failure_reason_override != NULL
        ? failure_reason_override
        : (failure_detail != NULL && failure_detail->reason != NULL
            ? failure_detail->reason : "none");
    PeakHookRequestSource request_source = PEAK_HOOK_REQUEST_SOURCE_NONE;
    gulong request_calls = 0;
    double request_ratio = 0.0;
    double request_global_overhead = 0.0;
    double request_total_time = 0.0;
    double request_rate = 0.0;
    double trace_now;
    double trace_elapsed_time;
    uint64_t accounting_wall_ns;
    double accounting_wall_s = 0.0;
    double accounting_ratio = 0.0;
    PeakDetachAccountingSnapshot detach_accounting;
    gboolean accounting_valid;

    if (hook_id < peak_hook_address_count) {
        if (peak_hook_pending_request_source != NULL) {
            request_source = peak_hook_pending_request_source[hook_id];
        }
        if (peak_hook_pending_request_calls != NULL) {
            request_calls = peak_hook_pending_request_calls[hook_id];
        }
        if (peak_hook_pending_request_ratio != NULL) {
            request_ratio = peak_hook_pending_request_ratio[hook_id];
        }
        if (peak_hook_pending_request_global_overhead != NULL) {
            request_global_overhead =
                peak_hook_pending_request_global_overhead[hook_id];
        }
        if (peak_hook_pending_request_total_time != NULL) {
            request_total_time = peak_hook_pending_request_total_time[hook_id];
        }
        if (peak_hook_pending_request_rate != NULL) {
            request_rate = peak_hook_pending_request_rate[hook_id];
        }
    }

    trace_now = peak_second();
    trace_elapsed_time = peak_general_listener_elapsed_at(trace_now);
    if (trace_elapsed_time <= 0.0) {
        trace_elapsed_time = 1e-12;
    }
    accounting_valid =
        peak_general_listener_runtime_accounting_snapshot(&detach_accounting);
    accounting_wall_ns =
        peak_general_listener_control_wall_ns_since_heartbeat(
            &detach_accounting);
    accounting_wall_s = (double)accounting_wall_ns / 1e9;
    accounting_ratio = accounting_wall_s / trace_elapsed_time;

    fprintf(fp,
            "%.9f,%lu,%s,%s,%s,%d,%s,%u,%.9f,%u,%.3f,%u,%s,%s,%ld,0x%llx,0x%llx,%s,%lu,%.12f,%.9f,%.9f,%.9f,%llu,%.9f,%.9f,%d,%llu\n",
            trace_now,
            (unsigned long)hook_id,
            hook_id < peak_hook_address_count && peak_hook_strings != NULL &&
                    peak_hook_strings[hook_id] != NULL
                ? peak_hook_strings[hook_id]
                : "<unknown>",
            peak_detach_controller_operation_string(operation),
            result != NULL ? result : "<unknown>",
            physical ? 1 : 0,
            peak_detach_controller_status_string(status),
            retry_count,
            pending_age_s,
            batch_size,
            stop_window_us,
            batch_id,
            peak_detach_controller_status_string(last_retry_status),
            failure_reason,
            failure_detail != NULL ? failure_detail->tid : 0,
            (unsigned long long)(failure_detail != NULL ? failure_detail->pc : 0),
            (unsigned long long)(failure_detail != NULL ? failure_detail->aux : 0),
            peak_hook_request_source_string(request_source),
            request_calls,
            request_ratio,
            request_global_overhead,
            request_total_time,
            request_rate,
            (unsigned long long)
                peak_general_listener_control_window_count_since_heartbeat(
                    &detach_accounting),
            accounting_wall_s,
            accounting_ratio,
            accounting_valid ? 1 : 0,
            (unsigned long long)
                peak_general_listener_failed_window_count_since_heartbeat(
                    &detach_accounting));
}

static void
peak_general_controller_trace_mutation_detail(size_t hook_id,
                                              PeakDetachOperation operation,
                                              const char* result,
                                              gboolean physical,
                                              PeakDetachStatus status,
                                              unsigned int retry_count,
                                              double pending_age_s,
                                              unsigned int batch_size,
                                              double stop_window_us,
                                              unsigned int batch_id,
                                              PeakDetachStatus last_retry_status,
                                              const char* failure_reason_override)
{
    FILE* fp = peak_general_controller_trace_open();
    peak_general_controller_trace_mutation_row(
        fp, hook_id, operation, result, physical, status, retry_count,
        pending_age_s, batch_size, stop_window_us, batch_id, last_retry_status,
        failure_reason_override);
    peak_general_controller_trace_close(fp);
}

static void
peak_general_controller_trace_mutation(size_t hook_id,
                                       PeakDetachOperation operation,
                                       const char* result,
                                       gboolean physical,
                                       PeakDetachStatus status)
{
    if (!peak_general_controller_trace_enabled()) {
        return;
    }

    peak_general_controller_trace_mutation_detail(hook_id,
                                                  operation,
                                                  result,
                                                  physical,
                                                  status,
                                                  hook_id < peak_hook_address_count &&
                                                          peak_hook_retry_count != NULL
                                                      ? peak_hook_retry_count[hook_id]
                                                      : 0,
                                                  0.0,
                                                  1,
                                                  strcmp(result, "prepare-failed") == 0
                                                      ? 0.0
                                                      : peak_detach_controller_last_stop_window_us(),
                                                  0,
                                                  hook_id < peak_hook_address_count &&
                                                          peak_hook_last_retry_status != NULL
                                                      ? peak_hook_last_retry_status[hook_id]
                                                      : PEAK_DETACH_STATUS_SAFE,
                                                  NULL);
}

static unsigned int
peak_general_controller_allocate_batch_id_unlocked(void)
{
    unsigned int batch_id = peak_general_controller_next_batch_id++;

    if (batch_id == 0) {
        batch_id = peak_general_controller_next_batch_id++;
    }
    if (peak_general_controller_next_batch_id == 0) {
        peak_general_controller_next_batch_id = 1;
    }
    return batch_id;
}

static gboolean
peak_symbol_should_use_cpp_map(const char* symbol)
{
    return symbol != NULL &&
           (g_str_has_prefix(symbol, "_Z") ||
            strstr(symbol, "::") != NULL ||
            strchr(symbol, '(') != NULL ||
            strchr(symbol, '<') != NULL ||
            strchr(symbol, '!') != NULL ||
            strstr(symbol, "operator") != NULL ||
            (strchr(symbol, '+') != NULL &&
             peak_target_selector_has_top_level_offset(symbol)));
}

gpointer
peak_general_listener_find_function(const char* symbol)
{
    if (symbol == NULL) {
        return NULL;
    }

#ifdef PEAK_HAVE_STARTUP_SYMBOL_SCOPE
    gpointer scoped_address;
    if (peak_target_startup_symbol_lookup(symbol, &scoped_address))
        return scoped_address;
#endif
#if defined(PEAK_ATTACH_RUNTIME)
    return dlsym(RTLD_DEFAULT, symbol);
#elif defined(__APPLE__)
    gpointer address;

    address = gum_find_function(symbol);
    if (address == NULL) {
        address = dlsym(RTLD_DEFAULT, symbol);
    }
    return address;
#else
    return gum_find_function(symbol);
#endif
}

/* Invocation listener and thread-pause primitives. */
static void peak_general_listener_iface_init(gpointer g_iface, gpointer iface_data);

G_DEFINE_TYPE_EXTENDED(PeakGeneralListener,
                       peak_general_listener,
                       G_TYPE_OBJECT,
                       0,
                       G_IMPLEMENT_INTERFACE(GUM_TYPE_INVOCATION_LISTENER,
                                             peak_general_listener_iface_init))
typedef struct _PeakGeneralInvocationEntry {
    PeakGeneralListener* listener;
    gpointer function_context;
    gpointer caller_return_address;
    gpointer stack_address;
    guint gum_stack_depth;
    gboolean fast_dispatch;
    guint64 start_ns;
    gdouble child_time;
} PeakGeneralInvocationEntry;

typedef struct _PeakGeneralThreadState {
    gulong level;
    gulong capacity;
    PeakGeneralInvocationEntry* entries;
    PeakGeneralInvocationEntry entries_inline[16];
    size_t self_mapped_id;
    gboolean self_mapped_valid;
    gboolean initialized;
    gboolean in_callback;
    gboolean dropped_thread_noted;
    guint fast_ignore_level;
} PeakGeneralThreadState;

typedef struct _PeakInvocationData {
    gdouble start_time;
    gulong stack_level;
    gboolean initialized;
} PeakInvocationData;

#if defined(__APPLE__)
#define PEAK_LISTENER_FAST_DISPATCH_SECTION __attribute__((noinline))
#else
#define PEAK_LISTENER_FAST_DISPATCH_SECTION \
    __attribute__((section("peak_listener_fast_dispatch"), noinline, noclone))

extern const guint8 __start_peak_listener_fast_dispatch[];
extern const guint8 __stop_peak_listener_fast_dispatch[];
#endif

/*
 * PEAK is loaded during process startup (normally through LD_PRELOAD), so its
 * callback TLS can use the initial-exec model. This keeps every steady-state
 * access relative to the thread pointer instead of calling __tls_get_addr.
 */
#if defined(PEAK_ATTACH_RUNTIME)
/* Existing threads allocate this TLS block on first access after injection. */
static __thread GumInvocationListener* peak_calibration_listener;
static __thread guint peak_calibration_callbacks;
static __thread PeakGeneralThreadState thread_data;
#else
static __thread PeakGeneralThreadState thread_data
    __attribute__((tls_model("initial-exec")));
#endif

#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_general_listener_test_fast_close_pause = 0;
static _Atomic int peak_general_listener_test_fast_close_held = 0;
static _Atomic int peak_general_listener_test_fast_close_released = 0;
static _Atomic int peak_general_listener_test_fast_abandon_pause = 0;
static _Atomic int peak_general_listener_test_fast_abandon_held = 0;
static _Atomic int peak_general_listener_test_fast_abandon_released = 0;
static _Atomic int peak_general_listener_test_fast_abandon_waiting = 0;
static _Atomic int peak_general_listener_test_fast_preclose_pause = 0;
static _Atomic int peak_general_listener_test_fast_preclose_held = 0;
static _Atomic int peak_general_listener_test_fast_preclose_released = 0;
static _Atomic int peak_general_listener_test_fast_close_waiting = 0;
static void peak_general_listener_test_fast_pause(
    _Atomic int* pause,
    _Atomic int* held,
    _Atomic int* released);
#endif

pthread_once_t pthread_pause_once_ctrl = PTHREAD_ONCE_INIT;
pthread_mutex_t heartbeat_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  heartbeat_cond  = PTHREAD_COND_INITIALIZER;
static __thread int last_cont_id = -1;
static _Atomic int global_session_counter = 0;
static int pthread_pause_ack_pipe[2] = { -1, -1 };

static gboolean peak_general_controller_flush_teardown(void);
static gboolean peak_general_listener_prepare_fast_detach(
    GumInterceptor* target_interceptor,
    gpointer address,
    GumInvocationListener* listener);
static gboolean peak_general_listener_pop_invocation(PeakInvocationData* priv,
                                                     gdouble* child_duration_out);
static inline __attribute__((always_inline)) gboolean
peak_general_listener_try_publish_detach_count_request_snapshot(
    PeakGeneralListener* listener,
    unsigned long long control);
static gulong peak_general_listener_total_calls(PeakGeneralListener* listener);
static inline gulong
peak_general_listener_num_calls_load(const gulong* slot);
void pthread_pause_enable(void);
void pthread_pause_disable(void);

#define PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE 64

static inline gulong*
peak_general_listener_num_calls_slot(PeakGeneralListener* listener,
                                     size_t thread_id)
{
    return (gulong*)((guint8*)listener->num_calls +
                     thread_id * PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

static inline _Atomic double*
peak_general_listener_total_time_slot(PeakGeneralListener* listener,
                                      size_t thread_id)
{
    return (_Atomic double*)((guint8*)listener->total_time +
                      thread_id * PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

static inline _Atomic double*
peak_general_listener_exclusive_time_slot(PeakGeneralListener* listener,
                                          size_t thread_id)
{
    return (_Atomic double*)((guint8*)listener->exclusive_time +
                      thread_id * PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

static inline _Atomic float*
peak_general_listener_max_time_slot(PeakGeneralListener* listener,
                                    size_t thread_id)
{
    return (_Atomic float*)((guint8*)listener->max_time +
                     thread_id * PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

static inline _Atomic float*
peak_general_listener_min_time_slot(PeakGeneralListener* listener,
                                    size_t thread_id)
{
    return (_Atomic float*)((guint8*)listener->min_time +
                     thread_id * PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

static inline _Atomic gulong*
peak_general_listener_timed_calls_slot(PeakGeneralListener* listener,
                                       size_t thread_id)
{
    return (_Atomic gulong*)((guint8*)listener->timed_calls +
                              thread_id * PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

/* Timing and its completion counter fit in the original 64-byte slot. */
_Static_assert(sizeof(_Atomic double) == 8 && _Alignof(_Atomic double) <= 8,
               "atomic double must fit the timing slot");
_Static_assert(sizeof(_Atomic float) == 4 && _Alignof(_Atomic float) <= 4,
               "atomic float must fit the timing slot");
_Static_assert(sizeof(_Atomic gulong) <= 8 && _Alignof(_Atomic gulong) <= 8,
               "atomic completion count must fit the timing slot");
_Static_assert(__atomic_always_lock_free(8, 0) &&
                   __atomic_always_lock_free(4, 0),
               "timing slots must be lock-free");

static inline _Atomic guint*
peak_general_listener_fast_active_slot(PeakGeneralListener* listener,
                                       size_t thread_id)
{
    return (_Atomic guint*)((guint8*)listener->fast_active +
                            thread_id *
                                PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE);
}

static inline gboolean
peak_general_listener_fast_active_add(PeakGeneralListener* listener,
                                      size_t thread_id)
{
    _Atomic guint* slot =
        peak_general_listener_fast_active_slot(listener, thread_id);
    guint active = atomic_load_explicit(slot, memory_order_relaxed);

    if (G_UNLIKELY(active == G_MAXUINT)) {
        return FALSE;
    }
    atomic_store_explicit(slot, active + 1U, memory_order_relaxed);
    return TRUE;
}

static inline void
peak_general_listener_fast_active_remove(PeakGeneralListener* listener,
                                         size_t thread_id)
{
    _Atomic guint* slot =
        peak_general_listener_fast_active_slot(listener, thread_id);
    guint active = atomic_load_explicit(slot, memory_order_relaxed);

    if (active > 0) {
        atomic_store_explicit(slot, active - 1U, memory_order_relaxed);
    }
}

static gboolean PEAK_LISTENER_FAST_DISPATCH_SECTION
peak_general_listener_fast_abandon_remove(PeakGeneralListener* listener,
                                          size_t thread_id)
{
    /*
     * Normal enter/leave callbacks are covered by the mutation guard's full
     * trampoline/dispatch PC classification. Thread cleanup and non-local
     * unwind are the exception: publish them in a slow-path reader count so
     * active_close can choose exactly one side of the seed boundary.
     */
    for (;;) {
        if (atomic_load_explicit(&listener->fast_lifetime_closing,
                                 memory_order_seq_cst) != 0) {
#ifdef PEAK_ENABLE_TEST_HOOKS
            atomic_fetch_add_explicit(
                &peak_general_listener_test_fast_abandon_waiting,
                1,
                memory_order_acq_rel);
#endif
            while (g_atomic_int_get(
                       &listener->fast_listener.release_required) == 0) {
#if defined(__x86_64__) || defined(__amd64__)
                __asm__ volatile("pause");
#elif defined(__aarch64__)
                __asm__ volatile("yield");
#endif
            }
            peak_general_listener_fast_active_remove(listener, thread_id);
            return TRUE;
        }

        atomic_fetch_add_explicit(&listener->fast_lifetime_abandoners,
                                  1,
                                  memory_order_seq_cst);
        if (atomic_load_explicit(&listener->fast_lifetime_closing,
                                 memory_order_seq_cst) == 0) {
            peak_general_listener_fast_active_remove(listener, thread_id);
#ifdef PEAK_ENABLE_TEST_HOOKS
            peak_general_listener_test_fast_pause(
                &peak_general_listener_test_fast_preclose_pause,
                &peak_general_listener_test_fast_preclose_held,
                &peak_general_listener_test_fast_preclose_released);
#endif
            atomic_fetch_sub_explicit(&listener->fast_lifetime_abandoners,
                                      1,
                                      memory_order_seq_cst);
            return FALSE;
        }
        atomic_fetch_sub_explicit(&listener->fast_lifetime_abandoners,
                                  1,
                                  memory_order_seq_cst);
    }
}

static void PEAK_LISTENER_FAST_DISPATCH_SECTION
peak_general_listener_abandon_entry(PeakGeneralThreadState* state,
                                    PeakGeneralInvocationEntry* entry)
{
    if (entry->fast_dispatch && entry->listener != NULL) {
        gboolean release_required =
            peak_general_listener_fast_abandon_remove(
                entry->listener, state->self_mapped_id);
        if (release_required) {
#ifdef PEAK_ENABLE_TEST_HOOKS
            peak_general_listener_test_fast_pause(
                &peak_general_listener_test_fast_abandon_pause,
                &peak_general_listener_test_fast_abandon_held,
                &peak_general_listener_test_fast_abandon_released);
#endif
            gum_interceptor_peak_release_fast_invocation(
                entry->function_context,
                &entry->listener->fast_listener);
        }
    }
}

static void
peak_general_listener_thread_state_release_frames(PeakGeneralThreadState* state)
{
    if (state == NULL) {
        return;
    }

    while (state->level > 0) {
        state->level--;
        peak_general_listener_abandon_entry(state,
                                            &state->entries[state->level]);
    }
    if (state->entries != NULL &&
        state->entries != state->entries_inline) {
        g_free(state->entries);
        state->entries = state->entries_inline;
    }
    state->capacity = G_N_ELEMENTS(state->entries_inline);
    state->level = 0;
    state->in_callback = FALSE;
}

static void
peak_general_listener_thread_state_destroy(void* data)
{
    PeakGeneralThreadState* state = data;

    peak_general_listener_thread_state_release_frames(state);
    if (state == NULL) {
        return;
    }
    state->self_mapped_valid = FALSE;
    state->initialized = FALSE;
    state->dropped_thread_noted = FALSE;
}

void
peak_general_listener_release_current_thread_state(void)
{
    if (thread_data.initialized) {
        peak_general_listener_thread_state_destroy(&thread_data);
    }
}

void
peak_general_listener_release_current_thread_frames_preserve_slot(void)
{
    if (!thread_data.initialized) {
        return;
    }
    peak_general_listener_thread_state_release_frames(&thread_data);
    /* Keep the slot identity live through later application TLS destructors.
     * A destructor is allowed to enter an instrumented target after PEAK's
     * key has run in the same iteration; it must take the normal fast path
     * rather than becoming an untracked fallback caller. */
}

#ifdef PEAK_ENABLE_TEST_HOOKS
PEAK_API gulong
peak_general_listener_test_current_invocation_level(void)
{
    return thread_data.initialized ? thread_data.level : 0;
}
#endif

static void
peak_general_listener_thread_state_initialize(void)
{
    gboolean mapped_found = FALSE;
    size_t mapped_tid;

    if (G_LIKELY(thread_data.initialized)) {
        return;
    }

    mapped_found = pthread_listener_current_thread_slot(&mapped_tid);
    if (!mapped_found || mapped_tid >= peak_max_num_threads) {
        mapped_tid = SIZE_MAX;
        mapped_found = FALSE;
    }

    thread_data.level = 0;
    thread_data.capacity = G_N_ELEMENTS(thread_data.entries_inline);
    thread_data.entries = thread_data.entries_inline;
    thread_data.self_mapped_id = mapped_tid;
    thread_data.self_mapped_valid = mapped_found;
    thread_data.initialized = TRUE;

    thread_data.dropped_thread_noted = FALSE;
}

void
peak_general_listener_note_dropped_current_thread(void)
{
    atomic_fetch_add_explicit(&peak_general_listener_dropped_calls,
                              1,
                              memory_order_relaxed);
    if (!thread_data.dropped_thread_noted) {
        thread_data.dropped_thread_noted = TRUE;
        atomic_fetch_add_explicit(&peak_general_listener_dropped_threads,
                                  1,
                                  memory_order_relaxed);
    }
}

void
peak_general_listener_exclude_current_thread(void)
{
    pthread_listener_exclude_current_thread();
}

static void
peak_general_listener_grow_invocation_stack(void)
{
    if (G_UNLIKELY(thread_data.level == thread_data.capacity)) {
        gulong old_capacity = thread_data.capacity;
        gulong new_capacity = old_capacity * 2;

        /*
         * Expansion is deliberately outside the steady-state inline depth.
         * Keep the controller's stop signal blocked while the allocator may
         * hold libc/GLib locks needed by the controller itself.
         */
        pthread_pause_disable();
        if (thread_data.entries == thread_data.entries_inline) {
            PeakGeneralInvocationEntry* expanded =
                g_new(PeakGeneralInvocationEntry, new_capacity);
            memcpy(expanded,
                   thread_data.entries_inline,
                   sizeof(PeakGeneralInvocationEntry) * old_capacity);
            thread_data.entries = expanded;
        } else {
            thread_data.entries = g_renew(PeakGeneralInvocationEntry,
                                          thread_data.entries,
                                          new_capacity);
        }
        pthread_pause_enable();
        thread_data.capacity = new_capacity;
    }
}

static inline __attribute__((always_inline)) PeakGeneralInvocationEntry*
peak_general_listener_push_invocation(PeakInvocationData* priv)
{
    if (G_UNLIKELY(thread_data.level == thread_data.capacity)) {
        peak_general_listener_grow_invocation_stack();
    }
    PeakGeneralInvocationEntry* entry =
        &thread_data.entries[thread_data.level];
    entry->child_time = 0.0;
    entry->fast_dispatch = FALSE;
    thread_data.level++;
    if (priv != NULL) {
        priv->stack_level = thread_data.level;
    }
    return entry;
}

static inline gpointer
peak_general_listener_invocation_stack_address(
    const GumInvocationContext* context)
{
    if (context == NULL || context->cpu_context == NULL) {
        return NULL;
    }
#if defined(__x86_64__) || defined(__amd64__)
    return (gpointer)(uintptr_t)context->cpu_context->rsp;
#elif defined(__aarch64__)
    return (gpointer)(uintptr_t)context->cpu_context->sp;
#else
    return NULL;
#endif
}

#if defined(__linux__)
static int pthread_pause_deadline_ms(const struct timespec* deadline)
{
    struct timespec now;
    long long remaining_ns;

    clock_gettime(CLOCK_REALTIME, &now);
    remaining_ns = ((long long)deadline->tv_sec - (long long)now.tv_sec) * 1000000000LL +
                   ((long long)deadline->tv_nsec - (long long)now.tv_nsec);
    if (remaining_ns <= 0) {
        return 0;
    }

    remaining_ns = (remaining_ns + 999999LL) / 1000000LL;
    return remaining_ns > G_MAXINT ? G_MAXINT : (int)remaining_ns;
}

static int pthread_pause_wait_for_ack(int session_id, const struct timespec* deadline)
{
    if (pthread_pause_ack_pipe[0] < 0) {
        return -1;
    }

    for (;;) {
        int ack_session_id = -1;
        ssize_t nread = read(pthread_pause_ack_pipe[0],
                             &ack_session_id,
                             sizeof(ack_session_id));

        if (nread == sizeof(ack_session_id)) {
            if (ack_session_id == session_id) {
                return 0;
            }
            continue;
        }
        if (nread == -1 && errno == EINTR) {
            continue;
        }
        if (nread == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd;
            int timeout_ms = pthread_pause_deadline_ms(deadline);
            int poll_ret;

            if (timeout_ms <= 0) {
                return 1;
            }

            pfd.fd = pthread_pause_ack_pipe[0];
            pfd.events = POLLIN;
            pfd.revents = 0;
            poll_ret = poll(&pfd, 1, timeout_ms);
            if (poll_ret > 0) {
                continue;
            }
            if (poll_ret == 0) {
                return 1;
            }
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }

        return -1;
    }
}

void pthread_pause_handler(int signal, siginfo_t* info, void* context)
{
    (void)context;
    int session_id = 0;
    if (info != NULL) {
        session_id = info->si_value.sival_int;
    }

    if (signal == PEAK_SIG_STOP) {
        if (pthread_pause_ack_pipe[1] >= 0) {
            ssize_t nwritten = write(pthread_pause_ack_pipe[1],
                                     &session_id,
                                     sizeof(session_id));
            (void)nwritten;
        }

        if (last_cont_id >= session_id) {
            return;
        }

        sigset_t block_set, original_mask, wait_set;

        sigemptyset(&block_set);
        sigaddset(&block_set, PEAK_SIG_CONT);
        pthread_sigmask(SIG_BLOCK, &block_set, &original_mask);

        if (last_cont_id >= session_id) {
            pthread_sigmask(SIG_SETMASK, &original_mask, NULL);
            return;
        }

        sigemptyset(&wait_set);
        sigaddset(&wait_set, PEAK_SIG_CONT);

        for (;;) {
            siginfo_t cont_info;
            struct timespec timeout;
            int ret;

            clock_gettime(CLOCK_REALTIME, &timeout);
            timeout.tv_sec += sig_cont_wait_interval / 1000000000;
            timeout.tv_nsec += sig_cont_wait_interval % 1000000000;

            if (timeout.tv_nsec >= 1000000000) {
                timeout.tv_sec += 1;
                timeout.tv_nsec -= 1000000000;
            }

            ret = sigtimedwait(&wait_set, &cont_info, &timeout);
            if (ret == -1) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }

            if (ret == PEAK_SIG_CONT) {
                int cont_id = cont_info.si_value.sival_int;

                if (cont_id > last_cont_id) {
                    last_cont_id = cont_id;
                }

                if (cont_id >= session_id) {
                    break;
                }
            }
        }

        pthread_sigmask(SIG_SETMASK, &original_mask, NULL);
    } else if (signal == PEAK_SIG_CONT) {
        if (session_id > last_cont_id) {
            last_cont_id = session_id;
        }
    } else {
        return;
    }
}

void pthread_pause_once(void)
{
    if (pipe2(pthread_pause_ack_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        pthread_pause_ack_pipe[0] = -1;
        pthread_pause_ack_pipe[1] = -1;
    }

    /* Prepare the pause-signal set. */
    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, PEAK_SIG_STOP);
    sigaddset(&sigset, PEAK_SIG_CONT);

    /* Register restartable pause-signal handlers with sigaction(). */
    const struct sigaction pause_sa = {
        .sa_sigaction = pthread_pause_handler,
        .sa_mask = sigset,
        .sa_flags = SA_RESTART | SA_SIGINFO,
        .sa_restorer = NULL
    };
    sigaction(PEAK_SIG_STOP, &pause_sa, NULL);
    sigaction(PEAK_SIG_CONT, &pause_sa, NULL);
}

#define pthread_pause_init() (pthread_once(&pthread_pause_once_ctrl, &pthread_pause_once))

void pthread_pause_enable()
{
    pthread_pause_init();
    /* Prepare the pause-signal set. */
    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, PEAK_SIG_STOP);
    sigaddset(&sigset, PEAK_SIG_CONT);
    /* Unblock pause signals for the current thread. */
    pthread_sigmask(SIG_UNBLOCK, &sigset, NULL);
}

void pthread_pause_disable()
{
    /*
     * Block pause signals around signal-unsafe work such as mutex operations
     * or stdio, then re-enable them after the critical section.
     */
    pthread_pause_init();

    /* Block pause signals for the current thread. */
    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, PEAK_SIG_STOP);
    sigaddset(&sigset, PEAK_SIG_CONT);
    pthread_sigmask(SIG_BLOCK, &sigset, NULL);
}

static int pthread_pause_mapped(pthread_t thread, size_t mapped_id, int* session_id_out)
{
    union sigval sv;
    int session_id = atomic_fetch_add(&global_session_counter, 1);

    if (session_id_out != NULL) {
        *session_id_out = -1;
    }

    if (mapped_id >= peak_max_num_threads) {
        return -1;
    }

    sv.sival_int = session_id;

    while (pthread_sigqueue(thread, PEAK_SIG_STOP, sv) == -1) {
        if (errno != EAGAIN) {
            return -1;
        }
        usleep(1000);
    }

    if (session_id_out != NULL) {
        *session_id_out = session_id;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += sig_stop_ack_wait_interval / 1000000000;
    ts.tv_nsec += sig_stop_ack_wait_interval % 1000000000;

    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000;
    }

    return pthread_pause_wait_for_ack(session_id, &ts);
}

int pthread_pause(pthread_t thread, int* session_id_out)
{
    gboolean mapped_found = FALSE;
    size_t mapped_id = pthread_listener_lookup_thread(thread, &mapped_found);

    if (!mapped_found || mapped_id >= peak_max_num_threads) {
        if (session_id_out != NULL) {
            *session_id_out = -1;
        }
        return -1;
    }

    return pthread_pause_mapped(thread, mapped_id, session_id_out);
}

int pthread_unpause(pthread_t thread, int session_id)
{
    union sigval sv;
    sv.sival_int = session_id;

    while (pthread_sigqueue(thread, PEAK_SIG_CONT, sv) == -1) {
        if (errno != EAGAIN) {
            return -1;
        }
        usleep(1000);
    }

    return 0;
}
#else
void pthread_pause_enable(void)
{
}

void pthread_pause_disable(void)
{
}

static int
pthread_pause_mapped(pthread_t thread, size_t mapped_id, int* session_id_out)
{
    (void)thread;
    (void)mapped_id;
    if (session_id_out != NULL) {
        *session_id_out = -1;
    }
    return -1;
}

int pthread_pause(pthread_t thread, int* session_id_out)
{
    return pthread_pause_mapped(thread, 0, session_id_out);
}

int pthread_unpause(pthread_t thread, int session_id)
{
    (void)thread;
    (void)session_id;
    return -1;
}
#endif

static gboolean peak_general_hook_is_published_unlocked(size_t hook_id)
{
    return peak_hook_states != NULL &&
           hook_address != NULL &&
           array_listener != NULL &&
           hook_id < peak_hook_address_count &&
           hook_address[hook_id] != NULL &&
           array_listener[hook_id] != NULL;
}

static void peak_general_listener_publish_legacy_flags_unlocked(size_t hook_id)
{
    if (hook_id >= peak_hook_address_count ||
        peak_need_detach == NULL ||
        peak_detached == NULL) {
        return;
    }

    switch (peak_hook_states[hook_id]) {
        case PEAK_HOOK_DETACH_REQUESTED:
        case PEAK_HOOK_DETACHING:
            peak_need_detach[hook_id] = TRUE;
            peak_detached[hook_id] = FALSE;
            break;
        case PEAK_HOOK_DETACHED:
        case PEAK_HOOK_REATTACH_REQUESTED:
        case PEAK_HOOK_REATTACHING:
        case PEAK_HOOK_SHUTDOWN:
            peak_need_detach[hook_id] = FALSE;
            peak_detached[hook_id] = TRUE;
            break;
        case PEAK_HOOK_UNRESOLVED:
        case PEAK_HOOK_ATTACHED:
        default:
            peak_need_detach[hook_id] = FALSE;
            peak_detached[hook_id] = FALSE;
            break;
    }
}
/* Controller state transitions. */

static gboolean
peak_general_controller_status_is_retryable(PeakDetachStatus status)
{
    switch (status) {
        case PEAK_DETACH_STATUS_FILESYSTEM_STAT_BUSY:
        case PEAK_DETACH_STATUS_TIMEOUT:
        case PEAK_DETACH_STATUS_CLASSIFY_FAILED:
        case PEAK_DETACH_STATUS_ERROR:
            return TRUE;
        case PEAK_DETACH_STATUS_SAFE:
        case PEAK_DETACH_STATUS_COMPATIBILITY_ALLOWED:
        case PEAK_DETACH_STATUS_DISABLED:
        case PEAK_DETACH_STATUS_UNSUPPORTED:
        case PEAK_DETACH_STATUS_MISSING_GUM_API:
        case PEAK_DETACH_STATUS_PERMISSION_DENIED:
        default:
            return FALSE;
    }
}

static const char*
peak_hook_request_source_string(PeakHookRequestSource source)
{
    switch (source) {
        case PEAK_HOOK_REQUEST_SOURCE_API:
            return "api";
        case PEAK_HOOK_REQUEST_SOURCE_DETACH_COUNT:
            return "detach-count";
        case PEAK_HOOK_REQUEST_SOURCE_PER_TARGET_HEARTBEAT:
            return "per-target-heartbeat";
        case PEAK_HOOK_REQUEST_SOURCE_GLOBAL_HEARTBEAT:
            return "global-heartbeat";
        case PEAK_HOOK_REQUEST_SOURCE_NONE:
        default:
            return "none";
    }
}

static void
peak_general_controller_clear_pending_request_context_unlocked(size_t hook_id)
{
    if (hook_id >= peak_hook_address_count) {
        return;
    }

    if (peak_hook_pending_request_source != NULL) {
        peak_hook_pending_request_source[hook_id] =
            PEAK_HOOK_REQUEST_SOURCE_NONE;
    }
    if (peak_hook_pending_request_calls != NULL) {
        peak_hook_pending_request_calls[hook_id] = 0;
    }
    if (peak_hook_pending_request_ratio != NULL) {
        peak_hook_pending_request_ratio[hook_id] = 0.0;
    }
    if (peak_hook_pending_request_global_overhead != NULL) {
        peak_hook_pending_request_global_overhead[hook_id] = 0.0;
    }
    if (peak_hook_pending_request_total_time != NULL) {
        peak_hook_pending_request_total_time[hook_id] = 0.0;
    }
    if (peak_hook_pending_request_rate != NULL) {
        peak_hook_pending_request_rate[hook_id] = 0.0;
    }
}

static void
peak_general_controller_set_pending_request_context_unlocked(
    size_t hook_id,
    PeakHookRequestSource source,
    gulong calls,
    double ratio,
    double global_overhead,
    double total_time,
    double rate)
{
    if (hook_id >= peak_hook_address_count) {
        return;
    }

    if (peak_hook_pending_request_source != NULL) {
        peak_hook_pending_request_source[hook_id] = source;
    }
    if (peak_hook_pending_request_calls != NULL) {
        peak_hook_pending_request_calls[hook_id] = calls;
    }
    if (peak_hook_pending_request_ratio != NULL) {
        peak_hook_pending_request_ratio[hook_id] = ratio;
    }
    if (peak_hook_pending_request_global_overhead != NULL) {
        peak_hook_pending_request_global_overhead[hook_id] = global_overhead;
    }
    if (peak_hook_pending_request_total_time != NULL) {
        peak_hook_pending_request_total_time[hook_id] = total_time;
    }
    if (peak_hook_pending_request_rate != NULL) {
        peak_hook_pending_request_rate[hook_id] = rate;
    }
}

static gboolean
peak_general_listener_positive_finite(double value)
{
    return value > 0.0 && value == value && value <= DBL_MAX;
}

static gboolean
peak_general_listener_nonnegative_finite(double value)
{
    return value >= 0.0 && value == value && value <= DBL_MAX;
}

static gboolean
peak_general_listener_add_nonnegative_finite(double lhs,
                                             double rhs,
                                             double* out)
{
    if (!peak_general_listener_nonnegative_finite(lhs) ||
        !peak_general_listener_nonnegative_finite(rhs) ||
        lhs > DBL_MAX - rhs) {
        return FALSE;
    }

    if (out != NULL) {
        *out = lhs + rhs;
    }
    return TRUE;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
static uint64_t
peak_general_listener_add_uint64_saturated(uint64_t lhs, uint64_t rhs)
{
    const uint64_t max_published = UINT64_MAX - 1;

    if (lhs >= max_published || rhs > max_published - lhs) {
        return max_published;
    }
    return lhs + rhs;
}

uint64_t
peak_general_listener_test_add_uint64_saturated(uint64_t lhs, uint64_t rhs)
{
    return peak_general_listener_add_uint64_saturated(lhs, rhs);
}
#endif

static gboolean
peak_general_listener_subtract_nonnegative_finite(double* value,
                                                  double amount)
{
    double result;

    if (value == NULL ||
        !peak_general_listener_nonnegative_finite(*value) ||
        !peak_general_listener_nonnegative_finite(amount) ||
        amount > *value) {
        return FALSE;
    }

    result = *value - amount;
    if (!peak_general_listener_nonnegative_finite(result)) {
        return FALSE;
    }
    *value = result;
    return TRUE;
}

static gboolean
peak_general_listener_multiply_nonnegative_finite(double lhs,
                                                  double rhs,
                                                  double* out)
{
    double result;

    if (!peak_general_listener_nonnegative_finite(lhs) ||
        !peak_general_listener_nonnegative_finite(rhs) ||
        (rhs > 0.0 && lhs > DBL_MAX / rhs)) {
        return FALSE;
    }

    result = lhs * rhs;
    if (!peak_general_listener_nonnegative_finite(result)) {
        return FALSE;
    }
    if (out != NULL) {
        *out = result;
    }
    return TRUE;
}

static double
peak_general_listener_control_risk_seconds(double raw_control_seconds)
{
    double risk_control_seconds = DBL_MAX;

    if (!peak_general_listener_multiply_nonnegative_finite(
            raw_control_seconds,
            (double)peak_general_listener_local_mpi_ranks(),
            &risk_control_seconds)) {
        return DBL_MAX;
    }
    return risk_control_seconds;
}

static gboolean
peak_general_listener_multiply_positive_finite(double lhs,
                                               double rhs,
                                               double* out)
{
    double result;

    if (!peak_general_listener_positive_finite(lhs) ||
        !peak_general_listener_positive_finite(rhs) ||
        lhs > DBL_MAX / rhs) {
        return FALSE;
    }

    result = lhs * rhs;
    if (!peak_general_listener_positive_finite(result)) {
        return FALSE;
    }
    if (out != NULL) {
        *out = result;
    }
    return TRUE;
}

static double
peak_general_listener_profile_seconds_floor(void)
{
    if (peak_general_listener_positive_finite(peak_general_overhead)) {
        return peak_general_overhead;
    }
    return 1e-12;
}

static double
peak_general_listener_saved_detach_profile_seconds_unlocked(
    size_t hook_id,
    double fallback_seconds)
{
    if (hook_id < peak_hook_address_count &&
        peak_hook_detach_profile_seconds != NULL &&
        peak_general_listener_positive_finite(
            peak_hook_detach_profile_seconds[hook_id])) {
        return peak_hook_detach_profile_seconds[hook_id];
    }
    if (peak_general_listener_positive_finite(fallback_seconds)) {
        return fallback_seconds;
    }
    return peak_general_listener_profile_seconds_floor();
}

static double
peak_general_listener_projected_detach_profile_seconds_unlocked(
    size_t hook_id,
    double current_profile_seconds)
{
    double saved_seconds = 0.0;
    gboolean have_saved = FALSE;
    gboolean have_current =
        peak_general_listener_positive_finite(current_profile_seconds);

    if (hook_id < peak_hook_address_count &&
        peak_hook_detach_profile_seconds != NULL &&
        peak_general_listener_positive_finite(
            peak_hook_detach_profile_seconds[hook_id])) {
        saved_seconds = peak_hook_detach_profile_seconds[hook_id];
        have_saved = TRUE;
    }

    if (have_saved && have_current) {
        return saved_seconds > current_profile_seconds
                   ? saved_seconds
                   : current_profile_seconds;
    }
    if (have_saved) {
        return saved_seconds;
    }
    if (have_current) {
        return current_profile_seconds;
    }
    return peak_general_listener_profile_seconds_floor();
}

static double
peak_general_listener_historical_profile_rate(double projected_seconds,
                                              double elapsed_seconds)
{
    double rate;

    if (!peak_general_listener_positive_finite(projected_seconds) ||
        !peak_general_listener_positive_finite(elapsed_seconds) ||
        projected_seconds == DBL_MAX) {
        return DBL_MAX;
    }

    rate = projected_seconds / elapsed_seconds;
    return peak_general_listener_positive_finite(rate) ? rate : DBL_MAX;
}

static double
peak_general_listener_next_observation_lease_seconds(
    double request_rate,
    double observation_horizon_seconds)
{
    double lease_seconds = 0.0;

    if (!peak_general_listener_positive_finite(request_rate) ||
        !peak_general_listener_positive_finite(observation_horizon_seconds) ||
        request_rate == DBL_MAX) {
        return DBL_MAX;
    }

    if (!peak_general_listener_multiply_positive_finite(
            request_rate,
            observation_horizon_seconds,
            &lease_seconds)) {
        return DBL_MAX;
    }

    return lease_seconds;
}

static gboolean
peak_general_listener_hook_is_attached_for_policy_unlocked(size_t hook_id)
{
    if (hook_id >= peak_hook_address_count) {
        return FALSE;
    }

    if (peak_hook_states != NULL) {
        return peak_hook_states[hook_id] == PEAK_HOOK_ATTACHED;
    }
    return peak_detached == NULL || !peak_detached[hook_id];
}

static double
peak_general_listener_heartbeat_overhead_seconds_unlocked(void)
{
    double seconds = 0.0;

    if (heartbeat_overhead == NULL) {
        return 0.0;
    }

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (hook_address != NULL &&
            array_listener != NULL &&
            hook_address[i] &&
            array_listener[i] &&
            peak_general_listener_positive_finite(heartbeat_overhead[i]) &&
            seconds <= DBL_MAX - heartbeat_overhead[i]) {
            seconds += heartbeat_overhead[i];
        }
    }

    return seconds;
}

static void
peak_general_listener_snapshot_heartbeat_overhead_seconds_unlocked(void)
{
    peak_general_listener_final_heartbeat_overhead_seconds =
        peak_general_listener_heartbeat_overhead_seconds_unlocked();
}

static double
peak_general_listener_report_heartbeat_overhead_seconds(void)
{
    double seconds;

    pthread_mutex_lock(&lock);
    seconds = heartbeat_overhead != NULL
                  ? peak_general_listener_heartbeat_overhead_seconds_unlocked()
                  : peak_general_listener_final_heartbeat_overhead_seconds;
    pthread_mutex_unlock(&lock);
    return seconds;
}

static void
peak_general_listener_note_detach_profile_seconds_unlocked(size_t hook_id)
{
    double profile_seconds = 0.0;
    double fallback_seconds = 0.0;
    double detached_profile_seconds = 0.0;
    gboolean have_detached_sample = FALSE;

    if (hook_id >= peak_hook_address_count ||
        peak_hook_detach_profile_seconds == NULL) {
        return;
    }

    have_detached_sample =
        peak_general_listener_refresh_hook_sample_cache_unlocked(
            hook_id, SIZE_MAX,
            NULL,
            &detached_profile_seconds);
    if (have_detached_sample) {
        fallback_seconds = detached_profile_seconds;
    }

    if (peak_hook_pending_request_ratio != NULL &&
        peak_hook_pending_request_total_time != NULL) {
        (void)peak_general_listener_multiply_positive_finite(
            peak_hook_pending_request_ratio[hook_id],
            peak_hook_pending_request_total_time[hook_id],
            &profile_seconds);
    }

    if (!have_detached_sample &&
        peak_hook_pending_request_calls != NULL &&
        peak_general_listener_positive_finite(peak_general_overhead) &&
        (double)peak_hook_pending_request_calls[hook_id] <=
            DBL_MAX / peak_general_overhead) {
        fallback_seconds =
            (double)peak_hook_pending_request_calls[hook_id] *
            peak_general_overhead;
    }
    if (!have_detached_sample &&
        heartbeat_overhead != NULL &&
        peak_general_listener_positive_finite(heartbeat_overhead[hook_id]) &&
        fallback_seconds <= DBL_MAX - heartbeat_overhead[hook_id]) {
        fallback_seconds += heartbeat_overhead[hook_id];
    }
    if (!peak_general_listener_positive_finite(fallback_seconds) &&
        peak_general_listener_positive_finite(
            peak_hook_detach_profile_seconds[hook_id])) {
        fallback_seconds = peak_hook_detach_profile_seconds[hook_id];
    }

    peak_hook_detach_profile_seconds[hook_id] =
        peak_general_listener_positive_finite(profile_seconds)
            ? profile_seconds
            : peak_general_listener_saved_detach_profile_seconds_unlocked(
                  hook_id,
                  fallback_seconds);
}

static void
peak_general_controller_reset_retry_unlocked(size_t hook_id)
{
    if (hook_id >= peak_hook_address_count ||
        peak_hook_next_retry_time == NULL ||
        peak_hook_retry_count == NULL) {
        return;
    }

    peak_hook_next_retry_time[hook_id] = 0.0;
    peak_hook_retry_count[hook_id] = 0;
    if (peak_hook_last_retry_status != NULL) {
        peak_hook_last_retry_status[hook_id] = PEAK_DETACH_STATUS_SAFE;
    }
    if (peak_hook_pending_observed_time != NULL) {
        peak_hook_pending_observed_time[hook_id] = 0.0;
    }
    peak_general_controller_clear_pending_request_context_unlocked(hook_id);
}

static void
peak_general_controller_mark_pending_started_unlocked(size_t hook_id,
                                                      double now)
{
    if (peak_hook_pending_observed_time == NULL ||
        hook_id >= peak_hook_address_count ||
        peak_hook_pending_observed_time[hook_id] > 0.0) {
        return;
    }

    peak_hook_pending_observed_time[hook_id] = now;
}

static void
peak_general_listener_note_detach_success_unlocked(size_t hook_id,
                                                   double now)
{
    if (peak_hook_last_detach_time == NULL || hook_id >= peak_hook_address_count) {
        return;
    }

    peak_hook_last_detach_time[hook_id] = now;
}

static void
peak_general_listener_note_reattach_success_unlocked(size_t hook_id)
{
    if (hook_id >= peak_hook_address_count ||
        peak_hook_reattach_request_calls == NULL ||
        peak_hook_reattach_request_calls_valid == NULL ||
        peak_hook_pending_request_calls == NULL) {
        return;
    }

    if (peak_hook_reattach_request_calls_valid[hook_id] &&
        array_listener_revisited != NULL &&
        peak_hook_pending_request_calls[hook_id] >
            peak_hook_reattach_request_calls[hook_id]) {
        array_listener_revisited[hook_id] = TRUE;
    }
    peak_hook_reattach_request_calls[hook_id] =
        peak_hook_pending_request_calls[hook_id];
    peak_hook_reattach_request_calls_valid[hook_id] = TRUE;
}

static gboolean
peak_general_listener_reattach_cooldown_ready_unlocked(size_t hook_id,
                                                       double now)
{
    if (peak_reattach_cooldown_s <= 0.0 ||
        peak_hook_last_detach_time == NULL ||
        hook_id >= peak_hook_address_count ||
        peak_hook_last_detach_time[hook_id] <= 0.0) {
        return TRUE;
    }

    return now - peak_hook_last_detach_time[hook_id] >=
           peak_reattach_cooldown_s;
}

static void
peak_general_controller_note_retry_unlocked(size_t hook_id,
                                            PeakDetachStatus status)
{
    if (hook_id >= peak_hook_address_count ||
        peak_hook_next_retry_time == NULL ||
        peak_hook_retry_count == NULL ||
        !peak_general_controller_status_is_retryable(status)) {
        return;
    }

    unsigned int retry_count = peak_hook_retry_count[hook_id];
    unsigned int shift = retry_count < 6 ? retry_count : 6;
    double delay = peak_controller_retry_base_delay * (double)(1U << shift);

    if (delay > peak_controller_retry_max_delay) {
        delay = peak_controller_retry_max_delay;
    }
    if (retry_count < G_MAXUINT) {
        peak_hook_retry_count[hook_id] = retry_count + 1;
    }
    peak_hook_next_retry_time[hook_id] = peak_second() + delay;
    if (peak_hook_last_retry_status != NULL) {
        peak_hook_last_retry_status[hook_id] = status;
    }
}

static gboolean
peak_general_controller_retry_budget_exceeded_unlocked(size_t hook_id,
                                                       double now)
{
    double pending_age_s;
    unsigned int retry_count;

    if (hook_id >= peak_hook_address_count) {
        return FALSE;
    }

    retry_count = peak_hook_retry_count != NULL ? peak_hook_retry_count[hook_id] : 0;
    pending_age_s = peak_general_controller_pending_age_for_trace_unlocked(hook_id, now);

    if (peak_controller_max_retry_count > 0 &&
        retry_count >= peak_controller_max_retry_count) {
        return TRUE;
    }

    return peak_controller_max_pending_age_s > 0.0 &&
           pending_age_s >= peak_controller_max_pending_age_s;
}

static gboolean
peak_general_controller_retry_ready_unlocked(size_t hook_id, double now)
{
    if (hook_id >= peak_hook_address_count ||
        peak_hook_next_retry_time == NULL) {
        return TRUE;
    }

    return peak_hook_next_retry_time[hook_id] <= 0.0 ||
           peak_hook_next_retry_time[hook_id] <= now;
}

static inline __attribute__((always_inline)) PeakHookState
peak_general_listener_callback_hook_state(unsigned long long control)
{
    return (PeakHookState)(control & PEAK_CALLBACK_HOOK_STATE_MASK);
}

static inline __attribute__((always_inline)) gboolean
peak_general_listener_first_attached_generation_is_adjacent(
    unsigned long long unresolved_control,
    unsigned long long attached_control)
{
    return peak_general_listener_callback_hook_state(unresolved_control) ==
               PEAK_HOOK_UNRESOLVED &&
           peak_general_listener_callback_hook_state(attached_control) ==
               PEAK_HOOK_ATTACHED &&
           (attached_control & ~PEAK_CALLBACK_HOOK_CONTROL_LOW_MASK) ==
               (unresolved_control &
                ~PEAK_CALLBACK_HOOK_CONTROL_LOW_MASK) +
                   PEAK_CALLBACK_HOOK_GENERATION_INCREMENT;
}

static inline __attribute__((always_inline)) gboolean
peak_general_listener_try_publish_detach_count_request_snapshot(
    PeakGeneralListener* listener,
    unsigned long long control)
{
    if (peak_general_listener_callback_hook_state(control) !=
            PEAK_HOOK_ATTACHED ||
        (control & PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) != 0) {
        return FALSE;
    }

    unsigned long long desired =
        control | PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT;
    return atomic_compare_exchange_strong_explicit(
        &listener->callback_hook_control,
        &control,
        desired,
        memory_order_acq_rel,
        memory_order_relaxed);
}

static inline __attribute__((always_inline)) gboolean
peak_general_listener_try_publish_initial_detach_count_crossing_snapshot(
    PeakGeneralListener* listener,
    unsigned long long* control)
{
    if (peak_general_listener_callback_hook_state(*control) !=
            PEAK_HOOK_UNRESOLVED ||
        (*control & (PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT |
                     PEAK_CALLBACK_INITIAL_DETACH_COUNT_CROSSING_BIT)) != 0) {
        return FALSE;
    }

    unsigned long long desired =
        *control | PEAK_CALLBACK_INITIAL_DETACH_COUNT_CROSSING_BIT;
    return atomic_compare_exchange_strong_explicit(
        &listener->callback_hook_control,
        control,
        desired,
        memory_order_acq_rel,
        memory_order_relaxed);
}

static gboolean
peak_general_listener_publish_callback_hook_state(
    PeakGeneralListener* listener,
    PeakHookState state)
{
    unsigned long long control =
        atomic_load_explicit(&listener->callback_hook_control,
                             memory_order_relaxed);
    gboolean carried_initial_crossing;
    unsigned long long desired;
    do {
        unsigned long long generation =
            (control & ~PEAK_CALLBACK_HOOK_CONTROL_LOW_MASK) +
            PEAK_CALLBACK_HOOK_GENERATION_INCREMENT;
        carried_initial_crossing =
            state == PEAK_HOOK_ATTACHED &&
            peak_general_listener_callback_hook_state(control) ==
                PEAK_HOOK_UNRESOLVED &&
            (control &
             PEAK_CALLBACK_INITIAL_DETACH_COUNT_CROSSING_BIT) != 0;
        desired =
            generation |
            (unsigned long long)state |
            (carried_initial_crossing ?
                 PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT :
                 0);
        /*
         * A callback may publish the initial-crossing bit while the first
         * ATTACHED state is being published.  Retrying this state-writer CAS
         * carries that bit into the new generation's request; every other
         * transition advances the generation and clears both callback bits.
         */
    } while (!atomic_compare_exchange_weak_explicit(
        &listener->callback_hook_control,
        &control,
        desired,
        memory_order_release,
        memory_order_relaxed));
    return carried_initial_crossing;
}

static void
peak_general_controller_set_state_unlocked(size_t hook_id, PeakHookState state)
{
    if (peak_hook_states == NULL || hook_id >= peak_hook_address_count) {
        return;
    }

    peak_hook_states[hook_id] = state;
    gboolean detach_count_request_published = FALSE;
    if (array_listener != NULL && array_listener[hook_id] != NULL) {
        PeakGeneralListener* listener =
            PEAKGENERAL_LISTENER(array_listener[hook_id]);
        detach_count_request_published =
            peak_general_listener_publish_callback_hook_state(listener, state);
    }
    peak_general_listener_publish_legacy_flags_unlocked(hook_id);
    if (detach_count_request_published) {
        peak_general_listener_controller_wake();
    }
    peak_hook_status_store(hook_id, state);
}

static gboolean
peak_general_controller_mpi_finalize_requested(void)
{
    return atomic_load_explicit(&peak_general_mpi_finalize_requested,
                                memory_order_acquire);
}

void
peak_general_listener_controller_mark_attached_unlocked(size_t hook_id)
{
    peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_ATTACHED);
}

static gboolean
peak_general_listener_request_detach_with_context_unlocked(
    size_t hook_id,
    PeakHookRequestSource source,
    gulong calls,
    double ratio,
    double global_overhead,
    double total_time,
    double rate)
{
    if (peak_general_controller_mpi_finalize_requested()) {
        return FALSE;
    }

    if (!peak_general_hook_is_published_unlocked(hook_id)) {
        return FALSE;
    }

    switch (peak_hook_states[hook_id]) {
        case PEAK_HOOK_ATTACHED:
            peak_general_controller_reset_retry_unlocked(hook_id);
            peak_general_controller_mark_pending_started_unlocked(hook_id,
                                                                  peak_second());
            peak_general_controller_set_pending_request_context_unlocked(
                hook_id,
                source,
                calls,
                ratio,
                global_overhead,
                total_time,
                rate);
            peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACH_REQUESTED);
            return TRUE;
        case PEAK_HOOK_DETACH_REQUESTED:
        case PEAK_HOOK_DETACHING:
            return TRUE;
        default:
            return FALSE;
    }
}

static gboolean
peak_general_listener_request_detach_unlocked(size_t hook_id)
{
    return peak_general_listener_request_detach_with_context_unlocked(
        hook_id,
        PEAK_HOOK_REQUEST_SOURCE_API,
        0,
        0.0,
        0.0,
        0.0,
        0.0);
}

static gboolean
peak_general_listener_request_reattach_with_context_unlocked(
    size_t hook_id,
    PeakHookRequestSource source,
    gulong calls,
    double ratio,
    double global_overhead,
    double total_time,
    double rate)
{
    if (peak_general_controller_mpi_finalize_requested()) {
        return FALSE;
    }

    if (!peak_general_hook_is_published_unlocked(hook_id)) {
        return FALSE;
    }

    switch (peak_hook_states[hook_id]) {
        case PEAK_HOOK_DETACHED:
            if (array_listener_gum_detached != NULL &&
                array_listener_gum_detach_flushed != NULL &&
                array_listener_gum_detached[hook_id] &&
                !array_listener_gum_detach_flushed[hook_id]) {
                return FALSE;
            }
            peak_general_controller_reset_retry_unlocked(hook_id);
            peak_general_controller_mark_pending_started_unlocked(hook_id,
                                                                  peak_second());
            peak_general_controller_set_pending_request_context_unlocked(
                hook_id,
                source,
                calls,
                ratio,
                global_overhead,
                total_time,
                rate);
            peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_REATTACH_REQUESTED);
            return TRUE;
        case PEAK_HOOK_REATTACH_REQUESTED:
        case PEAK_HOOK_REATTACHING:
            return TRUE;
        default:
            return FALSE;
    }
}

static gboolean
peak_general_listener_request_reattach_unlocked(size_t hook_id)
{
    gulong calls = 0;

    if (hook_id < peak_hook_address_count &&
        peak_hook_states != NULL &&
        peak_hook_states[hook_id] == PEAK_HOOK_DETACHED &&
        !peak_general_listener_refresh_hook_sample_cache_unlocked(
            hook_id, SIZE_MAX,
            &calls,
            NULL) &&
        !peak_general_listener_try_hook_sample_cache_unlocked(
            hook_id,
            &calls,
            NULL)) {
        return FALSE;
    }

    return peak_general_listener_request_reattach_with_context_unlocked(
        hook_id,
        PEAK_HOOK_REQUEST_SOURCE_API,
        calls,
        0.0,
        0.0,
        0.0,
        0.0);
}

gboolean peak_general_listener_request_detach(size_t hook_id)
{
    gboolean accepted;

    pthread_mutex_lock(&lock);
    accepted = peak_general_listener_request_detach_unlocked(hook_id);
    pthread_mutex_unlock(&lock);

    if (accepted) {
        peak_general_listener_controller_wake();
    }

    return accepted;
}

gboolean peak_general_listener_request_reattach(size_t hook_id)
{
    gboolean accepted;

    pthread_mutex_lock(&lock);
    accepted = peak_general_listener_request_reattach_unlocked(hook_id);
    pthread_mutex_unlock(&lock);

    if (accepted) {
        peak_general_listener_controller_wake();
    }

    return accepted;
}

PeakHookState peak_general_listener_hook_state(size_t hook_id)
{
    unsigned long long count = atomic_load_explicit(
        &peak_hook_status_published_count, memory_order_acquire);
#ifdef PEAK_ENABLE_TEST_HOOKS
    peak_hook_status_test_pause_if(1);
#endif
    if (hook_id >= count) {
        return PEAK_HOOK_UNRESOLVED;
    }
    PeakHookStatusChunk* chunk = peak_hook_status_chunk_for(
        hook_id,
        atomic_load_explicit(&peak_hook_status_root, memory_order_acquire));
#ifdef PEAK_ENABLE_TEST_HOOKS
    peak_hook_status_test_pause_if(2);
#endif
    /* A released count publication always follows its chunk publication. */
    if (chunk == NULL) {
        return PEAK_HOOK_UNRESOLVED;
    }
    return (PeakHookState)atomic_load_explicit(
        &chunk->states[hook_id - chunk->base], memory_order_acquire);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
gulong
peak_general_listener_test_call_count(size_t hook_id)
{
    gulong total = 0;

    pthread_mutex_lock(&lock);
    if (array_listener != NULL && hook_id < peak_hook_address_count &&
        array_listener[hook_id] != NULL) {
        PeakGeneralListener* listener =
            PEAKGENERAL_LISTENER(array_listener[hook_id]);
        g_mutex_lock(&listener->retired_mutex);
        total = listener->retired_num_calls;
        for (size_t index = 0; index < listener->fast_stats_capacity; index++) {
            gulong calls = peak_general_listener_num_calls_load(
                peak_general_listener_num_calls_slot(listener, index));
            total += calls;
        }
        g_mutex_unlock(&listener->retired_mutex);
    }
    pthread_mutex_unlock(&lock);
    return total;
}

gulong
peak_general_listener_test_startup_selector_batches(void)
{
    return atomic_load_explicit(&peak_general_listener_test_startup_selector_batch_count,
                                memory_order_relaxed);
}

const char*
peak_general_listener_test_demangled_name(size_t hook_id)
{
    if (peak_demangled_strings == NULL || hook_id >= peak_hook_address_count) {
        return NULL;
    }
    return peak_demangled_strings[hook_id];
}

PEAK_API gulong
peak_general_listener_test_thread_count(size_t hook_id)
{
    gulong total = 0;
    pthread_mutex_lock(&lock);
    if (array_listener != NULL && hook_id < peak_hook_address_count &&
        array_listener[hook_id] != NULL) {
        PeakGeneralListener* listener =
            PEAKGENERAL_LISTENER(array_listener[hook_id]);
        g_mutex_lock(&listener->retired_mutex);
        total = listener->retired_thread_count;
        for (size_t index = 0; index < listener->fast_stats_capacity; index++) {
            if (peak_general_listener_num_calls_load(
                    peak_general_listener_num_calls_slot(listener, index)) != 0) {
                total++;
            }
        }
        g_mutex_unlock(&listener->retired_mutex);
    }
    pthread_mutex_unlock(&lock);
    return total;
}

PEAK_API uint64_t
peak_general_listener_test_dropped_calls(void)
{
    return atomic_load_explicit(&peak_general_listener_dropped_calls,
                                memory_order_relaxed);
}

PEAK_API uint64_t
peak_general_listener_test_dropped_threads(void)
{
    return atomic_load_explicit(&peak_general_listener_dropped_threads,
                                memory_order_relaxed);
}
#endif

static gboolean
peak_general_controller_is_current_thread(void)
{
    return atomic_load(&general_controller_owner_known) &&
           pthread_equal(pthread_self(), general_controller_owner_thread);
}

static gboolean
peak_general_listener_provider_is_perfmap(const char* provider_name)
{
    return provider_name != NULL &&
           (g_ascii_strcasecmp(provider_name, "perfmap") == 0 ||
            g_ascii_strcasecmp(provider_name, "perf-map") == 0);
}

static gboolean
peak_general_listener_v8_optimized_symbol_matches_target(const char* target_name,
                                                         const char* symbol_name)
{
    const char* cursor = NULL;
    size_t target_len;
    size_t logical_len = 0;

    if (target_name == NULL || symbol_name == NULL) {
        return FALSE;
    }

    if (g_str_has_prefix(symbol_name, "JS:")) {
        cursor = symbol_name + 3;
    } else if (g_str_has_prefix(symbol_name, "LazyCompile:")) {
        cursor = symbol_name + 12;
    } else {
        return FALSE;
    }

    if (*cursor != '*') {
        return FALSE;
    }
    cursor++;
    if (*cursor == '\0') {
        return FALSE;
    }

    while (cursor[logical_len] != '\0' &&
           !g_ascii_isspace((guchar)cursor[logical_len])) {
        logical_len++;
    }

    target_len = strlen(target_name);
    return target_len == logical_len &&
           strncmp(target_name, cursor, logical_len) == 0;
}

static gboolean
peak_general_listener_dynamic_symbol_matches_target(const char* target_name,
                                                    const char* symbol_name,
                                                    const char* provider_name)
{
    if (target_name == NULL || symbol_name == NULL) {
        return FALSE;
    }

    if (strcmp(target_name, symbol_name) == 0) {
        return TRUE;
    }

    if (!peak_general_listener_provider_is_perfmap(provider_name)) {
        return FALSE;
    }

    return peak_general_listener_v8_optimized_symbol_matches_target(target_name,
                                                                    symbol_name);
}

gboolean
peak_general_listener_dynamic_symbol_matches_any_target(const char* symbol_name,
                                                        const char* provider_name)
{
    gboolean matched = FALSE;

    if (symbol_name == NULL || symbol_name[0] == '\0') {
        return FALSE;
    }

    pthread_mutex_lock(&lock);
    if (peak_hook_strings != NULL) {
        for (size_t i = 0; i < peak_hook_address_count; i++) {
            if (peak_hook_strings[i] != NULL &&
                peak_general_listener_dynamic_symbol_matches_target(
                    peak_hook_strings[i],
                    symbol_name,
                    provider_name)) {
                matched = TRUE;
                break;
            }
        }
    }
    pthread_mutex_unlock(&lock);

    return matched;
}

static gboolean
peak_general_listener_expand_dynamic_hook_tables_unlocked(
    const char* target_name,
    size_t* hook_id_out)
{
    size_t old_count = peak_hook_address_count;
    size_t new_count = old_count + 1;
    char* target_copy = NULL;
    char** new_hook_strings;

    if (target_name == NULL || target_name[0] == '\0') {
        return FALSE;
    }

    target_copy = strdup(target_name);
    if (target_copy == NULL) {
        return FALSE;
    }

    if (new_count < old_count || !peak_hook_status_reserve(new_count)) {
        free(target_copy);
        return FALSE;
    }

    new_hook_strings = realloc(peak_hook_strings,
                               sizeof(char*) * new_count);
    if (new_hook_strings == NULL) {
        free(target_copy);
        return FALSE;
    }
    peak_hook_strings = new_hook_strings;

    array_listener = g_renew(GumInvocationListener*, array_listener, new_count);
    array_listener_detached = g_renew(gboolean, array_listener_detached, new_count);
    array_listener_reattached = g_renew(gboolean, array_listener_reattached, new_count);
    array_listener_revisited =
        g_renew(gboolean, array_listener_revisited, new_count);
    array_listener_gum_detached =
        g_renew(gboolean, array_listener_gum_detached, new_count);
    array_listener_gum_detach_flushed =
        g_renew(gboolean, array_listener_gum_detach_flushed, new_count);
    peak_hook_last_detach_time =
        g_renew(double, peak_hook_last_detach_time, new_count);
    peak_hook_states = g_renew(PeakHookState, peak_hook_states, new_count);
    peak_hook_next_retry_time = g_renew(double, peak_hook_next_retry_time, new_count);
    peak_hook_pending_observed_time =
        g_renew(double, peak_hook_pending_observed_time, new_count);
    peak_hook_pending_request_source =
        g_renew(PeakHookRequestSource,
                peak_hook_pending_request_source,
                new_count);
    peak_hook_pending_request_calls =
        g_renew(gulong, peak_hook_pending_request_calls, new_count);
    peak_hook_pending_request_ratio =
        g_renew(double, peak_hook_pending_request_ratio, new_count);
    peak_hook_pending_request_global_overhead =
        g_renew(double, peak_hook_pending_request_global_overhead, new_count);
    peak_hook_pending_request_total_time =
        g_renew(double, peak_hook_pending_request_total_time, new_count);
    peak_hook_pending_request_rate =
        g_renew(double, peak_hook_pending_request_rate, new_count);
    peak_hook_detach_profile_seconds =
        g_renew(double, peak_hook_detach_profile_seconds, new_count);
    peak_hook_reattach_request_calls =
        g_renew(gulong, peak_hook_reattach_request_calls, new_count);
    peak_hook_reattach_request_calls_valid =
        g_renew(gboolean,
                peak_hook_reattach_request_calls_valid,
                new_count);
    peak_hook_cached_sample_calls =
        g_renew(gulong, peak_hook_cached_sample_calls, new_count);
    peak_hook_cached_sample_profile_seconds =
        g_renew(double, peak_hook_cached_sample_profile_seconds, new_count);
    peak_hook_cached_sample_valid =
        g_renew(gboolean, peak_hook_cached_sample_valid, new_count);
    peak_hook_retry_count =
        g_renew(unsigned int, peak_hook_retry_count, new_count);
    peak_hook_last_retry_status =
        g_renew(PeakDetachStatus, peak_hook_last_retry_status, new_count);
    hook_address = g_renew(gpointer, hook_address, new_count);
    peak_hook_provider_generation =
        g_renew(uint64_t, peak_hook_provider_generation, new_count);
    peak_demangled_strings = g_renew(char*, peak_demangled_strings, new_count);
    peak_need_detach = g_renew(gboolean, peak_need_detach, new_count);
    peak_detached = g_renew(gboolean, peak_detached, new_count);
    if (heartbeat_overhead != NULL) {
        heartbeat_overhead = g_renew(gdouble, heartbeat_overhead, new_count);
    }

    peak_hook_strings[old_count] = target_copy;
    array_listener[old_count] = NULL;
    array_listener_detached[old_count] = FALSE;
    array_listener_reattached[old_count] = FALSE;
    array_listener_revisited[old_count] = FALSE;
    array_listener_gum_detached[old_count] = FALSE;
    array_listener_gum_detach_flushed[old_count] = TRUE;
    peak_hook_last_detach_time[old_count] = 0.0;
    peak_hook_states[old_count] = PEAK_HOOK_UNRESOLVED;
    peak_hook_status_store(old_count, PEAK_HOOK_UNRESOLVED);
    peak_hook_next_retry_time[old_count] = 0.0;
    peak_hook_pending_observed_time[old_count] = 0.0;
    peak_hook_pending_request_source[old_count] =
        PEAK_HOOK_REQUEST_SOURCE_NONE;
    peak_hook_pending_request_calls[old_count] = 0;
    peak_hook_pending_request_ratio[old_count] = 0.0;
    peak_hook_pending_request_global_overhead[old_count] = 0.0;
    peak_hook_pending_request_total_time[old_count] = 0.0;
    peak_hook_pending_request_rate[old_count] = 0.0;
    peak_hook_detach_profile_seconds[old_count] = 0.0;
    peak_hook_reattach_request_calls[old_count] = 0;
    peak_hook_reattach_request_calls_valid[old_count] = FALSE;
    peak_hook_cached_sample_calls[old_count] = 0;
    peak_hook_cached_sample_profile_seconds[old_count] = 0.0;
    peak_hook_cached_sample_valid[old_count] = FALSE;
    peak_hook_retry_count[old_count] = 0;
    peak_hook_last_retry_status[old_count] = PEAK_DETACH_STATUS_SAFE;
    hook_address[old_count] = NULL;
    peak_hook_provider_generation[old_count] = 0;
    peak_demangled_strings[old_count] = NULL;
    peak_need_detach[old_count] = FALSE;
    peak_detached[old_count] = FALSE;
    if (heartbeat_overhead != NULL) {
        heartbeat_overhead[old_count] = 0.0;
    }

    peak_hook_address_count = new_count;
    atomic_store_explicit(&peak_hook_status_published_count,
                          new_count,
                          memory_order_release);
    if (hook_id_out != NULL) {
        *hook_id_out = old_count;
    }
    return TRUE;
}

PeakDynamicAttachResult
peak_general_listener_dynamic_attach_symbol(const char* symbol_name,
                                            gpointer symbol_address,
                                            gsize symbol_size,
                                            const char* provider_name,
                                            uint64_t provider_generation)
{
    (void)symbol_size;

    if (symbol_name == NULL || symbol_name[0] == '\0' ||
        symbol_address == NULL || peak_hook_address_count == 0) {
        return PEAK_DYNAMIC_ATTACH_NO_MATCH;
    }

    if (!peak_general_controller_is_current_thread()) {
        g_printerr("[peak] refusing JIT dynamic attach outside the general listener controller thread\n");
        return PEAK_DYNAMIC_ATTACH_FAILED;
    }

    PeakDynamicAttachResult result = PEAK_DYNAMIC_ATTACH_NO_MATCH;

    pthread_mutex_lock(&lock);
    if (peak_hook_strings == NULL ||
        hook_address == NULL ||
        array_listener == NULL ||
        peak_hook_states == NULL) {
        pthread_mutex_unlock(&lock);
        return PEAK_DYNAMIC_ATTACH_FAILED;
    }

    gboolean matched_target = FALSE;
    gboolean duplicate_address = FALSE;
    const char* target_for_new_generation = NULL;
    size_t selected_hook_id = (size_t)-1;

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (peak_hook_strings[i] == NULL) {
            continue;
        }
        if (!peak_general_listener_dynamic_symbol_matches_target(
                peak_hook_strings[i],
                symbol_name,
                provider_name)) {
            continue;
        }

        matched_target = TRUE;
        if (target_for_new_generation == NULL) {
            target_for_new_generation = peak_hook_strings[i];
        }

        if (hook_address[i] == symbol_address &&
            peak_general_listener_provider_is_perfmap(provider_name) &&
            peak_hook_provider_generation != NULL &&
            peak_hook_provider_generation[i] != provider_generation) {
            peak_hook_provider_generation[i] = provider_generation;
            result = PEAK_DYNAMIC_ATTACH_GENERATION_REFRESHED;
            duplicate_address = TRUE;
            break;
        }

        if (hook_address[i] == symbol_address) {
            duplicate_address = TRUE;
            result = PEAK_DYNAMIC_ATTACH_NO_MATCH;
            break;
        }

        if (selected_hook_id == (size_t)-1 &&
            hook_address[i] == NULL &&
            array_listener[i] == NULL &&
            peak_hook_states[i] == PEAK_HOOK_UNRESOLVED) {
            selected_hook_id = i;
        }
    }

    if (result == PEAK_DYNAMIC_ATTACH_NO_MATCH &&
        matched_target &&
        !duplicate_address &&
        selected_hook_id == (size_t)-1) {
        if (!peak_general_listener_expand_dynamic_hook_tables_unlocked(
                target_for_new_generation,
                &selected_hook_id)) {
            pthread_mutex_unlock(&lock);
            return PEAK_DYNAMIC_ATTACH_FAILED;
        }
    }

    if (!duplicate_address && selected_hook_id != (size_t)-1) {
        size_t i = selected_hook_id;
        if (!peak_general_listener_attach_target_is_supported(symbol_name,
                                                              symbol_address)) {
            g_printerr("[peak] skipping JIT attach for hook %lu (%s) from %s: unsafe Gum prologue\n",
                       (unsigned long)i,
                       symbol_name,
                       provider_name != NULL ? provider_name : "<unknown>");
            pthread_mutex_unlock(&lock);
            return PEAK_DYNAMIC_ATTACH_FAILED;
        }
        GumInvocationListener* new_listener =
            g_object_new(PEAKGENERAL_TYPE_LISTENER, NULL);
        PEAKGENERAL_LISTENER(new_listener)->hook_id = i;
        if (!peak_general_listener_is_ready(
                PEAKGENERAL_LISTENER(new_listener))) {
            g_printerr("[peak] skipping JIT attach for hook %lu (%s) from %s: unable to allocate listener statistics: %s\n",
                       (unsigned long)i,
                       symbol_name,
                       provider_name != NULL ? provider_name : "<unknown>",
                       g_strerror(PEAKGENERAL_LISTENER(new_listener)
                                      ->fast_stats_errno));
            peak_general_listener_free(PEAKGENERAL_LISTENER(new_listener));
            g_object_unref(new_listener);
            pthread_mutex_unlock(&lock);
            return PEAK_DYNAMIC_ATTACH_FAILED;
        }

        PeakGumTargetAttachPlan attach_plan;
        peak_gum_target_attach_plan(symbol_address, &attach_plan);
        PeakDetachRequest mutation_request = {
            .hook_id = i,
            .symbol_name = peak_hook_strings[i],
            .function_address = symbol_address,
            .interceptor = interceptor,
            .listener = new_listener,
            .operation = PEAK_DETACH_OPERATION_ATTACH,
            .attach_options = &attach_plan.options,
            .blocked_pc_start = attach_plan.mutation_guard_size > 0
                ? attach_plan.mutation_address
                : NULL,
            .blocked_pc_size = attach_plan.mutation_guard_size
        };
        PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;

        if (!peak_gum_module_mutation_try_begin()) {
            peak_general_listener_free(PEAKGENERAL_LISTENER(new_listener));
            g_object_unref(new_listener);
            pthread_mutex_unlock(&lock);
            return PEAK_DYNAMIC_ATTACH_RETRY;
        }
        if (!peak_detach_controller_prepare_hook_mutation(&mutation_request,
                                                          &detach_status)) {
            result = peak_general_controller_status_is_retryable(detach_status) ?
                         PEAK_DYNAMIC_ATTACH_RETRY :
                         PEAK_DYNAMIC_ATTACH_FAILED;
            peak_log_debug("[peak] %s JIT attach for hook %lu (%s) from %s: %s\n",
                       result == PEAK_DYNAMIC_ATTACH_RETRY ? "retrying" : "skipping",
                       (unsigned long)i,
                       symbol_name,
                       provider_name != NULL ? provider_name : "<unknown>",
                       peak_detach_controller_status_string(detach_status));
            peak_general_listener_free(PEAKGENERAL_LISTENER(new_listener));
            g_object_unref(new_listener);
            peak_gum_module_mutation_end();
            pthread_mutex_unlock(&lock);
            return result;
        }

        GumAttachReturn attach_status = GUM_ATTACH_OK;
        if (!peak_general_listener_initial_mutation_is_staged()) {
            gum_interceptor_begin_transaction(interceptor);
            attach_status =
                peak_general_listener_gum_attach_target(interceptor,
                                                        symbol_address,
                                                        new_listener,
                                                        &attach_plan);
            gum_interceptor_end_transaction(interceptor);
        }

        if (!peak_detach_controller_finish_hook_mutation(&mutation_request,
                                                         &detach_status)) {
            peak_detach_controller_abort_after_failed_finish("JIT attach finish",
                                                            detach_status);
        }
        peak_gum_module_mutation_end();

        if (attach_status == GUM_ATTACH_OK) {
            hook_address[i] = symbol_address;
            if (peak_hook_provider_generation != NULL) {
                peak_hook_provider_generation[i] = provider_generation;
            }
            g_free(peak_demangled_strings[i]);
            peak_demangled_strings[i] = g_strdup(peak_hook_strings[i]);
            array_listener[i] = new_listener;
            array_listener_gum_detached[i] = FALSE;
            array_listener_gum_detach_flushed[i] = TRUE;
            peak_general_controller_reset_retry_unlocked(i);
            peak_general_controller_set_state_unlocked(i, PEAK_HOOK_ATTACHED);
            result = PEAK_DYNAMIC_ATTACH_ATTACHED;
        } else {
            g_printerr("[peak] Gum JIT attach failed for hook %lu (%s) from %s, status=%d\n",
                       (unsigned long)i,
                       symbol_name,
                       provider_name != NULL ? provider_name : "<unknown>",
                       attach_status);
            peak_general_listener_free(PEAKGENERAL_LISTENER(new_listener));
            g_object_unref(new_listener);
            result = PEAK_DYNAMIC_ATTACH_FAILED;
        }
    }

    pthread_mutex_unlock(&lock);
    return result;
}
/* Controller execution. */

static gboolean peak_general_controller_pause_called_threads(
    size_t hook_id,
    pthread_t controller_tid,
    pthread_t* tid_keys,
    size_t* mapped_ids,
    int* pause_session_ids,
    int* pause_status,
    size_t snapshot_count)
{
    gboolean all_paused = TRUE;

    for (size_t s = 0; s < snapshot_count; s++) {
        pthread_t peak_tid_key = tid_keys[s];
        size_t cur_mapped_tid = mapped_ids[s];

        if (cur_mapped_tid < peak_max_num_threads &&
            peak_tid_key != controller_tid) {
            pause_status[s] =
                pthread_pause_mapped(peak_tid_key, cur_mapped_tid, &pause_session_ids[s]);
            if (pause_status[s] != 0) {
                all_paused = FALSE;
            }
        }
    }

    return all_paused;
}

static void peak_general_controller_resume_called_threads(
    size_t hook_id,
    pthread_t controller_tid,
    pthread_t* tid_keys,
    size_t* mapped_ids,
    int* pause_session_ids,
    int* pause_status,
    size_t snapshot_count)
{
    for (size_t s = 0; s < snapshot_count; s++) {
        pthread_t peak_tid_key = tid_keys[s];
        size_t cur_mapped_tid = mapped_ids[s];

        if (cur_mapped_tid < peak_max_num_threads &&
            peak_tid_key != controller_tid &&
            (pause_status[s] == 0 || pause_status[s] == 1) &&
            pause_session_ids[s] >= 0) {
            pthread_unpause(peak_tid_key, pause_session_ids[s]);
        }
    }
}

static gboolean
peak_general_controller_snapshot_is_safe(size_t hook_id,
                                         const size_t* mapped_ids,
                                         size_t snapshot_count,
                                         gboolean snapshot_complete)
{
    static gboolean warned_incomplete_snapshot = FALSE;
    static gboolean warned_over_capacity_thread = FALSE;

    if (!snapshot_complete) {
        if (!warned_incomplete_snapshot) {
            warned_incomplete_snapshot = TRUE;
            g_printerr("[peak] skipping physical detach/reattach because tracked thread snapshot exceeded PEAK thread capacity\n");
        }
        return FALSE;
    }

    for (size_t i = 0; i < snapshot_count; i++) {
        if (mapped_ids[i] >= peak_max_num_threads) {
            if (!warned_over_capacity_thread) {
                warned_over_capacity_thread = TRUE;
                g_printerr("[peak] skipping physical detach/reattach because tracked thread id %lu exceeds PEAK thread capacity %lu\n",
                           (unsigned long)mapped_ids[i],
                           (unsigned long)peak_max_num_threads);
            }
            return FALSE;
        }
    }

    return TRUE;
}

static gboolean
peak_general_controller_prepare_hook_mutation(size_t hook_id,
                                              GumInvocationListener* listener,
                                              PeakDetachOperation operation,
                                              const PeakGumTargetAttachPlan* attach_plan,
                                              PeakDetachStatus* status_out)
{
    PeakDetachRequest request = {
        .hook_id = hook_id,
        .symbol_name = hook_id < peak_hook_address_count ? peak_hook_strings[hook_id] : NULL,
        .function_address = hook_id < peak_hook_address_count ? hook_address[hook_id] : NULL,
        .interceptor = interceptor,
        .listener = listener,
        .operation = operation
    };
    if (operation == PEAK_DETACH_OPERATION_REATTACH && attach_plan != NULL) {
        request.blocked_pc_start = attach_plan->mutation_guard_size > 0
            ? attach_plan->mutation_address
            : NULL;
        request.blocked_pc_size = attach_plan->mutation_guard_size;
    }
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    /* The runtime caller has already acquired the gate without waiting. */
    if (operation == PEAK_DETACH_OPERATION_SHUTDOWN)
        peak_gum_module_mutation_begin();
    gboolean prepared = peak_detach_controller_prepare_hook_mutation(&request, &status);

    if (status_out != NULL) {
        *status_out = status;
    }

    if (!prepared) {
        peak_gum_module_mutation_end();
        peak_general_controller_trace_mutation(hook_id,
                                               operation,
                                               "prepare-failed",
                                               FALSE,
                                               status);
    }

    return prepared;
}

static gboolean
peak_general_controller_finish_hook_mutation(size_t hook_id,
                                             GumInvocationListener* listener,
                                             PeakDetachOperation operation,
                                             PeakDetachStatus* status_out)
{
    PeakDetachRequest request = {
        .hook_id = hook_id,
        .symbol_name = hook_id < peak_hook_address_count ? peak_hook_strings[hook_id] : NULL,
        .function_address = hook_id < peak_hook_address_count ? hook_address[hook_id] : NULL,
        .interceptor = interceptor,
        .listener = listener,
        .operation = operation
    };

    gboolean finished =
        peak_detach_controller_finish_hook_mutation(&request, status_out);
    peak_gum_module_mutation_end();
    return finished;
}

static gboolean
peak_general_controller_handle_prepare_failure_unlocked(size_t hook_id,
                                                        PeakHookState stable_state,
                                                        PeakDetachStatus status,
                                                        gboolean retry_attempted)
{
    if (peak_general_controller_status_is_retryable(status)) {
        PeakDetachStatus last_retry_status =
            peak_hook_last_retry_status != NULL && hook_id < peak_hook_address_count
                ? peak_hook_last_retry_status[hook_id]
                : PEAK_DETACH_STATUS_SAFE;

        if (retry_attempted)
            peak_general_controller_note_retry_unlocked(hook_id, status);
        if (!peak_general_controller_retry_budget_exceeded_unlocked(
                hook_id,
                peak_second())) {
            return TRUE;
        }

        g_printerr("[peak] Abandoning %s for hook %lu (%s) after %u retries and %.3fs pending age; leaving hook %s\n",
                   stable_state == PEAK_HOOK_ATTACHED ? "detach" : "reattach",
                   (unsigned long)hook_id,
                   hook_id < peak_hook_address_count &&
                           peak_hook_strings != NULL &&
                           peak_hook_strings[hook_id] != NULL
                       ? peak_hook_strings[hook_id]
                       : "<unknown>",
                   hook_id < peak_hook_address_count && peak_hook_retry_count != NULL
                       ? peak_hook_retry_count[hook_id]
                       : 0,
                   peak_general_controller_pending_age_for_trace_unlocked(
                       hook_id,
                       peak_second()),
                   stable_state == PEAK_HOOK_ATTACHED ? "attached" : "detached");
        peak_general_controller_trace_mutation_detail(
            hook_id,
            stable_state == PEAK_HOOK_ATTACHED ? PEAK_DETACH_OPERATION_DETACH
                                               : PEAK_DETACH_OPERATION_REATTACH,
            "retry-abandoned",
            FALSE,
            status,
            hook_id < peak_hook_address_count && peak_hook_retry_count != NULL
                ? peak_hook_retry_count[hook_id]
                : 0,
            peak_general_controller_pending_age_for_trace_unlocked(
                hook_id,
                peak_second()),
            1,
            0.0,
            0,
            last_retry_status,
            retry_attempted ? NULL : "pending-expired-before-prepare");
        peak_general_controller_reset_retry_unlocked(hook_id);
        peak_general_controller_set_state_unlocked(hook_id, stable_state);
        return FALSE;
    }

    peak_general_controller_reset_retry_unlocked(hook_id);
    peak_general_controller_set_state_unlocked(hook_id, stable_state);
    return FALSE;
}

static gboolean
peak_general_controller_pending_ready_unlocked(size_t hook_id, double now)
{
    /* Gate contention can defer pending work without a prepare failure. */
    if (peak_general_controller_retry_budget_exceeded_unlocked(hook_id, now)) {
        PeakHookState stable_state = peak_hook_states[hook_id] == PEAK_HOOK_DETACH_REQUESTED
            ? PEAK_HOOK_ATTACHED : PEAK_HOOK_DETACHED;
        return peak_general_controller_handle_prepare_failure_unlocked(
            hook_id, stable_state, PEAK_DETACH_STATUS_TIMEOUT, FALSE);
    }
    return peak_general_controller_retry_ready_unlocked(hook_id, now);
}

static gboolean peak_general_controller_detach_if_requested_unlocked(
    size_t hook_id,
    GumInvocationListener* listener,
    pthread_t controller_tid,
    pthread_t* tid_keys,
    size_t* mapped_ids,
    int* pause_session_ids,
    int* pause_status,
    size_t snapshot_count,
    gboolean snapshot_complete)
{
    if (!peak_general_hook_is_published_unlocked(hook_id) ||
        listener != array_listener[hook_id] ||
        peak_hook_states[hook_id] != PEAK_HOOK_DETACH_REQUESTED) {
        return FALSE;
    }

    if (!peak_gum_module_mutation_try_begin())
        return FALSE;

    {
        PeakDetachStatus prepare_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_prepare_hook_mutation(hook_id,
                                                           listener,
                                                           PEAK_DETACH_OPERATION_DETACH,
                                                           NULL,
                                                           &prepare_status)) {
            peak_general_controller_handle_prepare_failure_unlocked(hook_id,
                                                                    PEAK_HOOK_ATTACHED,
                                                                    prepare_status, TRUE);
            return FALSE;
        }
    }

    gboolean helper_holds_threads = peak_detach_controller_threads_are_held();
    gboolean helper_applied_physical_patch =
        peak_detach_controller_current_mutation_uses_physical_patch();

    if (!helper_holds_threads &&
        !peak_general_controller_snapshot_is_safe(hook_id,
                                                  mapped_ids,
                                                  snapshot_count,
                                                  snapshot_complete)) {
        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                          listener,
                                                          PEAK_DETACH_OPERATION_DETACH,
                                                          &finish_status)) {
            peak_detach_controller_abort_after_failed_finish("detach snapshot abort",
                                                            finish_status);
        }
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_DETACH,
                                               "snapshot-unsafe",
                                               helper_applied_physical_patch,
                                               finish_status);
        peak_general_controller_reset_retry_unlocked(hook_id);
        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_ATTACHED);
        return FALSE;
    }

    peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACHING);
    if (!helper_holds_threads &&
        !peak_general_controller_pause_called_threads(hook_id,
                                                      controller_tid,
                                                      tid_keys,
                                                      mapped_ids,
                                                      pause_session_ids,
                                                      pause_status,
                                                      snapshot_count)) {
        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                          listener,
                                                          PEAK_DETACH_OPERATION_DETACH,
                                                          &finish_status)) {
            peak_detach_controller_abort_after_failed_finish("detach pause abort",
                                                            finish_status);
        }
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_DETACH,
                                               "pause-failed",
                                               helper_applied_physical_patch,
                                               finish_status);
        peak_general_controller_resume_called_threads(hook_id,
                                                      controller_tid,
                                                      tid_keys,
                                                      mapped_ids,
                                                      pause_session_ids,
                                                      pause_status,
                                                      snapshot_count);
        peak_general_controller_reset_retry_unlocked(hook_id);
        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_ATTACHED);
        return FALSE;
    }

    if (!helper_applied_physical_patch) {
        if (!peak_general_listener_prepare_fast_detach(interceptor,
                                                       hook_address[hook_id],
                                                       listener)) {
            peak_detach_controller_abort_after_failed_finish(
                "Gum fast detach preparation",
                PEAK_DETACH_STATUS_ERROR);
            _exit(128);
        }
        gum_interceptor_begin_transaction(interceptor);
        gum_interceptor_detach(interceptor, listener);
        gum_interceptor_end_transaction(interceptor);
        array_listener_gum_detached[hook_id] = TRUE;
        array_listener_gum_detach_flushed[hook_id] =
            peak_general_controller_flush_teardown();
        if (!array_listener_gum_detach_flushed[hook_id]) {
            g_printerr("[peak] Gum detach for hook %lu (%s) did not flush; reattach disabled for this hook\n",
                       (unsigned long)hook_id,
                       peak_hook_strings[hook_id] != NULL ?
                           peak_hook_strings[hook_id] : "<unknown>");
        }
    }
    PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
    if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                      listener,
                                                      PEAK_DETACH_OPERATION_DETACH,
                                                      &finish_status)) {
        peak_detach_controller_abort_after_failed_finish("detach finish",
                                                        finish_status);
    }

    if (!helper_holds_threads) {
        peak_general_controller_resume_called_threads(hook_id,
                                                      controller_tid,
                                                      tid_keys,
                                                      mapped_ids,
                                                      pause_session_ids,
                                                      pause_status,
                                                      snapshot_count);
    }

    array_listener_detached[hook_id] = TRUE;
    peak_general_listener_note_detach_success_unlocked(hook_id,
                                                       peak_second());
    peak_general_listener_note_detach_profile_seconds_unlocked(hook_id);
    peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACHED);
    if (peak_general_controller_trace_enabled()) {
        unsigned int retry_count =
            peak_hook_retry_count != NULL ? peak_hook_retry_count[hook_id] : 0;
        PeakDetachStatus last_retry_status =
            peak_hook_last_retry_status != NULL ? peak_hook_last_retry_status[hook_id]
                                                : PEAK_DETACH_STATUS_SAFE;

        peak_general_controller_trace_mutation_detail(
            hook_id,
            PEAK_DETACH_OPERATION_DETACH,
            "success",
            helper_applied_physical_patch,
            finish_status,
            retry_count,
            peak_general_controller_pending_age_for_trace_unlocked(hook_id,
                                                                   peak_second()),
            1,
            peak_detach_controller_last_stop_window_us(),
            0,
            last_retry_status,
            NULL);
    }
    peak_general_controller_reset_retry_unlocked(hook_id);
    return TRUE;
}

static gboolean peak_general_controller_reattach_if_requested_unlocked(
    size_t hook_id,
    pthread_t controller_tid,
    pthread_t* tid_keys,
    size_t* mapped_ids,
    int* pause_session_ids,
    int* pause_status,
    size_t snapshot_count,
    gboolean snapshot_complete)
{
    if (!peak_general_hook_is_published_unlocked(hook_id) ||
        peak_hook_states[hook_id] != PEAK_HOOK_REATTACH_REQUESTED) {
        return FALSE;
    }

    PeakGumTargetAttachPlan attach_plan;
    peak_gum_target_attach_plan(hook_address[hook_id], &attach_plan);
    if (!peak_gum_module_mutation_try_begin())
        return FALSE;

    {
        PeakDetachStatus prepare_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_prepare_hook_mutation(hook_id,
                                                           array_listener[hook_id],
                                                           PEAK_DETACH_OPERATION_REATTACH,
                                                           &attach_plan,
                                                           &prepare_status)) {
            peak_general_controller_handle_prepare_failure_unlocked(hook_id,
                                                                    PEAK_HOOK_DETACHED,
                                                                    prepare_status, TRUE);
            return FALSE;
        }
    }

    gboolean helper_holds_threads = peak_detach_controller_threads_are_held();
    gboolean helper_applied_physical_patch =
        peak_detach_controller_current_mutation_uses_physical_patch();

    if (!helper_holds_threads &&
        !peak_general_controller_snapshot_is_safe(hook_id,
                                                  mapped_ids,
                                                  snapshot_count,
                                                  snapshot_complete)) {
        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                          array_listener[hook_id],
                                                          PEAK_DETACH_OPERATION_REATTACH,
                                                          &finish_status)) {
            peak_detach_controller_abort_after_failed_finish("reattach snapshot abort",
                                                            finish_status);
        }
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_REATTACH,
                                               "snapshot-unsafe",
                                               helper_applied_physical_patch,
                                               finish_status);
        peak_general_controller_reset_retry_unlocked(hook_id);
        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACHED);
        return FALSE;
    }

    peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_REATTACHING);
    if (!helper_holds_threads &&
        !peak_general_controller_pause_called_threads(hook_id,
                                                      controller_tid,
                                                      tid_keys,
                                                      mapped_ids,
                                                      pause_session_ids,
                                                      pause_status,
                                                      snapshot_count)) {
        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                          array_listener[hook_id],
                                                          PEAK_DETACH_OPERATION_REATTACH,
                                                          &finish_status)) {
            peak_detach_controller_abort_after_failed_finish("reattach pause abort",
                                                            finish_status);
        }
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_REATTACH,
                                               "pause-failed",
                                               helper_applied_physical_patch,
                                               finish_status);
        peak_general_controller_resume_called_threads(hook_id,
                                                      controller_tid,
                                                      tid_keys,
                                                      mapped_ids,
                                                      pause_session_ids,
                                                      pause_status,
                                                      snapshot_count);
        peak_general_controller_reset_retry_unlocked(hook_id);
        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACHED);
        return FALSE;
    }

    GumAttachReturn attach_status = GUM_ATTACH_OK;
    if (!helper_applied_physical_patch) {
        gum_interceptor_begin_transaction(interceptor);
        attach_status =
            peak_general_listener_gum_attach_target(interceptor,
                                                    hook_address[hook_id],
                                                    array_listener[hook_id],
                                                    &attach_plan);
        gum_interceptor_end_transaction(interceptor);
    }
    PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
    if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                      array_listener[hook_id],
                                                      PEAK_DETACH_OPERATION_REATTACH,
                                                      &finish_status)) {
        peak_detach_controller_abort_after_failed_finish("reattach finish",
                                                        finish_status);
    }

    if (!helper_holds_threads) {
        peak_general_controller_resume_called_threads(hook_id,
                                                      controller_tid,
                                                      tid_keys,
                                                      mapped_ids,
                                                      pause_session_ids,
                                                      pause_status,
                                                      snapshot_count);
    }

    if (attach_status != GUM_ATTACH_OK) {
        g_printerr("[peak] Gum reattach failed for hook %lu (%s), status=%d\n",
                   (unsigned long)hook_id,
                   peak_hook_strings[hook_id] != NULL ? peak_hook_strings[hook_id] : "<unknown>",
                   attach_status);
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_REATTACH,
                                               "gum-failed",
                                               helper_applied_physical_patch,
                                               finish_status);
        peak_general_controller_reset_retry_unlocked(hook_id);
        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACHED);
        return FALSE;
    }

    array_listener_gum_detached[hook_id] = FALSE;
    array_listener_gum_detach_flushed[hook_id] = TRUE;
    array_listener_reattached[hook_id] = TRUE;
    peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_ATTACHED);
    peak_general_listener_note_reattach_success_unlocked(hook_id);
    if (peak_general_controller_trace_enabled()) {
        unsigned int retry_count =
            peak_hook_retry_count != NULL ? peak_hook_retry_count[hook_id] : 0;
        PeakDetachStatus last_retry_status =
            peak_hook_last_retry_status != NULL ? peak_hook_last_retry_status[hook_id]
                                                : PEAK_DETACH_STATUS_SAFE;

        peak_general_controller_trace_mutation_detail(
            hook_id,
            PEAK_DETACH_OPERATION_REATTACH,
            "success",
            helper_applied_physical_patch,
            finish_status,
            retry_count,
            peak_general_controller_pending_age_for_trace_unlocked(hook_id,
                                                                   peak_second()),
            1,
            peak_detach_controller_last_stop_window_us(),
            0,
            last_retry_status,
            NULL);
    }
    peak_general_controller_reset_retry_unlocked(hook_id);
    return TRUE;
}

static gboolean peak_general_controller_shutdown_hook_unlocked(size_t hook_id,
                                                               pthread_t controller_tid,
                                                               pthread_t* tid_keys,
                                                               size_t* mapped_ids,
                                                               int* pause_session_ids,
                                                               int* pause_status,
                                                               size_t snapshot_count,
                                                               gboolean snapshot_complete,
                                                               PeakGeneralShutdownFailure* failure)
{
    if (!peak_general_hook_is_published_unlocked(hook_id)) {
        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_SHUTDOWN);
        return TRUE;
    }

    if ((peak_hook_states[hook_id] == PEAK_HOOK_DETACHED ||
         peak_hook_states[hook_id] == PEAK_HOOK_REATTACH_REQUESTED) &&
        !array_listener_gum_detached[hook_id]) {
        PeakDetachStatus prepare_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_prepare_hook_mutation(hook_id,
                                                           array_listener[hook_id],
                                                           PEAK_DETACH_OPERATION_SHUTDOWN,
                                                           NULL,
                                                           &prepare_status)) {
            peak_general_shutdown_failure_note(
                failure,
                PEAK_GENERAL_SHUTDOWN_FAILURE_PREPARE,
                prepare_status);
            return FALSE;
        }
        gboolean helper_applied_physical_patch =
            peak_detach_controller_current_mutation_uses_physical_patch();
        if (!peak_detach_controller_threads_are_held() &&
            !peak_general_controller_snapshot_is_safe(hook_id,
                                                      mapped_ids,
                                                      snapshot_count,
                                                      snapshot_complete)) {
            PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
            if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                              array_listener[hook_id],
                                                              PEAK_DETACH_OPERATION_SHUTDOWN,
                                                              &finish_status)) {
                peak_detach_controller_abort_after_failed_finish("detached shutdown snapshot abort",
                                                                finish_status);
            }
            peak_general_shutdown_failure_note(
                failure,
                PEAK_GENERAL_SHUTDOWN_FAILURE_SNAPSHOT_UNSAFE,
                PEAK_DETACH_STATUS_CLASSIFY_FAILED);
            peak_general_controller_trace_mutation(hook_id,
                                                   PEAK_DETACH_OPERATION_SHUTDOWN,
                                                   "snapshot-unsafe",
                                                   helper_applied_physical_patch,
                                                   finish_status);
            return FALSE;
        }
        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_listener_prepare_fast_detach(
                interceptor,
                hook_address[hook_id],
                array_listener[hook_id])) {
            peak_detach_controller_abort_after_failed_finish(
                "Gum fast shutdown preparation",
                PEAK_DETACH_STATUS_ERROR);
            _exit(128);
        }
        gum_interceptor_begin_transaction(interceptor);
        gum_interceptor_detach(interceptor, array_listener[hook_id]);
        gum_interceptor_end_transaction(interceptor);
        array_listener_gum_detached[hook_id] = TRUE;
        array_listener_gum_detach_flushed[hook_id] = FALSE;
        if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                          array_listener[hook_id],
                                                          PEAK_DETACH_OPERATION_SHUTDOWN,
                                                          &finish_status)) {
            peak_detach_controller_abort_after_failed_finish("detached shutdown finish",
                                                            finish_status);
        }
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_SHUTDOWN,
                                               "success",
                                               helper_applied_physical_patch,
                                               finish_status);
    } else if (peak_hook_states[hook_id] != PEAK_HOOK_DETACHED &&
               peak_hook_states[hook_id] != PEAK_HOOK_REATTACH_REQUESTED &&
               peak_hook_states[hook_id] != PEAK_HOOK_SHUTDOWN) {
        PeakDetachStatus prepare_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_prepare_hook_mutation(hook_id,
                                                           array_listener[hook_id],
                                                           PEAK_DETACH_OPERATION_SHUTDOWN,
                                                           NULL,
                                                           &prepare_status)) {
            peak_general_shutdown_failure_note(
                failure,
                PEAK_GENERAL_SHUTDOWN_FAILURE_PREPARE,
                prepare_status);
            return FALSE;
        }
        gboolean helper_holds_threads = peak_detach_controller_threads_are_held();
        gboolean helper_applied_physical_patch =
            peak_detach_controller_current_mutation_uses_physical_patch();

        if (!helper_holds_threads &&
            !peak_general_controller_snapshot_is_safe(hook_id,
                                                      mapped_ids,
                                                      snapshot_count,
                                                      snapshot_complete)) {
            PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
            if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                              array_listener[hook_id],
                                                              PEAK_DETACH_OPERATION_SHUTDOWN,
                                                              &finish_status)) {
                peak_detach_controller_abort_after_failed_finish("shutdown snapshot abort",
                                                                finish_status);
            }
            peak_general_shutdown_failure_note(
                failure,
                PEAK_GENERAL_SHUTDOWN_FAILURE_SNAPSHOT_UNSAFE,
                PEAK_DETACH_STATUS_CLASSIFY_FAILED);
            peak_general_controller_trace_mutation(hook_id,
                                                   PEAK_DETACH_OPERATION_SHUTDOWN,
                                                   "snapshot-unsafe",
                                                   helper_applied_physical_patch,
                                                   finish_status);
            return FALSE;
        }

        peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_DETACHING);
        if (!helper_holds_threads &&
            !peak_general_controller_pause_called_threads(hook_id,
                                                          controller_tid,
                                                          tid_keys,
                                                          mapped_ids,
                                                          pause_session_ids,
                                                          pause_status,
                                                          snapshot_count)) {
            PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
            if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                              array_listener[hook_id],
                                                              PEAK_DETACH_OPERATION_SHUTDOWN,
                                                              &finish_status)) {
                peak_detach_controller_abort_after_failed_finish("shutdown pause abort",
                                                                finish_status);
            }
            peak_general_shutdown_failure_note(
                failure,
                PEAK_GENERAL_SHUTDOWN_FAILURE_PAUSE_FAILED,
                PEAK_DETACH_STATUS_ERROR);
            peak_general_controller_trace_mutation(hook_id,
                                                   PEAK_DETACH_OPERATION_SHUTDOWN,
                                                   "pause-failed",
                                                   helper_applied_physical_patch,
                                                   finish_status);
            peak_general_controller_resume_called_threads(hook_id,
                                                          controller_tid,
                                                          tid_keys,
                                                          mapped_ids,
                                                          pause_session_ids,
                                                          pause_status,
                                                          snapshot_count);
            return FALSE;
        }

        if (!array_listener_gum_detached[hook_id]) {
            if (!peak_general_listener_prepare_fast_detach(
                    interceptor,
                    hook_address[hook_id],
                    array_listener[hook_id])) {
                peak_detach_controller_abort_after_failed_finish(
                    "Gum fast shutdown preparation",
                    PEAK_DETACH_STATUS_ERROR);
                _exit(128);
            }
            gum_interceptor_begin_transaction(interceptor);
            gum_interceptor_detach(interceptor, array_listener[hook_id]);
            gum_interceptor_end_transaction(interceptor);
            array_listener_gum_detached[hook_id] = TRUE;
            array_listener_gum_detach_flushed[hook_id] = FALSE;
        }

        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;
        if (!peak_general_controller_finish_hook_mutation(hook_id,
                                                          array_listener[hook_id],
                                                          PEAK_DETACH_OPERATION_SHUTDOWN,
                                                          &finish_status)) {
            peak_detach_controller_abort_after_failed_finish("shutdown finish",
                                                            finish_status);
        }
        peak_general_controller_trace_mutation(hook_id,
                                               PEAK_DETACH_OPERATION_SHUTDOWN,
                                               "success",
                                               helper_applied_physical_patch,
                                               finish_status);
        if (!helper_holds_threads) {
            peak_general_controller_resume_called_threads(hook_id,
                                                          controller_tid,
                                                          tid_keys,
                                                          mapped_ids,
                                                          pause_session_ids,
                                                          pause_status,
                                                          snapshot_count);
        }
    }

    peak_general_controller_set_state_unlocked(hook_id, PEAK_HOOK_SHUTDOWN);
    peak_general_controller_reset_retry_unlocked(hook_id);
    return TRUE;
}

static gboolean peak_general_controller_flush_teardown(void)
{
    const unsigned int max_attempts = 100;

    for (unsigned int attempt = 0; attempt < max_attempts; attempt++) {
        if (gum_interceptor_flush(interceptor)) {
            return TRUE;
        }
        usleep(1000);
    }

    return gum_interceptor_flush(interceptor);
}

static gboolean
peak_general_controller_has_pending_unlocked(void)
{
    if (peak_hook_states == NULL) {
        return FALSE;
    }

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (peak_hook_states[i] == PEAK_HOOK_DETACH_REQUESTED ||
            peak_hook_states[i] == PEAK_HOOK_REATTACH_REQUESTED) {
            return TRUE;
        }
    }

    return FALSE;
}

static void
peak_general_controller_observe_pending_for_trace_unlocked(size_t hook_id,
                                                           double now)
{
    if (peak_hook_pending_observed_time == NULL ||
        hook_id >= peak_hook_address_count) {
        return;
    }

    peak_general_controller_mark_pending_started_unlocked(hook_id, now);
}

static double
peak_general_controller_pending_age_for_trace_unlocked(size_t hook_id,
                                                       double now)
{
    if (peak_hook_pending_observed_time == NULL ||
        hook_id >= peak_hook_address_count ||
        peak_hook_pending_observed_time[hook_id] <= 0.0) {
        return 0.0;
    }

    return now - peak_hook_pending_observed_time[hook_id];
}

static size_t
peak_general_controller_collect_batch_unlocked(
    double now,
    PeakGeneralBatchCandidate* candidates,
    PeakDetachRequest* requests,
    size_t max_candidates)
{
    size_t count = 0;
    size_t total = peak_hook_address_count;
    size_t start = total > 0 ? peak_general_controller_batch_cursor % total : 0;
    size_t last_selected = start;
    gboolean selected_any = FALSE;

    for (size_t offset = 0; offset < total && count < max_candidates; offset++) {
        size_t i = (start + offset) % total;
        PeakDetachOperation operation;
        PeakHookState stable_state;

        if (peak_hook_states == NULL ||
            (peak_hook_states[i] != PEAK_HOOK_DETACH_REQUESTED &&
             peak_hook_states[i] != PEAK_HOOK_REATTACH_REQUESTED)) {
            continue;
        }
        if (!peak_general_controller_pending_ready_unlocked(i, now)) {
            continue;
        }
        if (!peak_general_hook_is_published_unlocked(i)) {
            continue;
        }

        if (peak_hook_states[i] == PEAK_HOOK_DETACH_REQUESTED) {
            operation = PEAK_DETACH_OPERATION_DETACH;
            stable_state = PEAK_HOOK_ATTACHED;
        } else {
            if (array_listener_gum_detached != NULL &&
                array_listener_gum_detach_flushed != NULL &&
                array_listener_gum_detached[i] &&
                !array_listener_gum_detach_flushed[i]) {
                continue;
            }
            operation = PEAK_DETACH_OPERATION_REATTACH;
            stable_state = PEAK_HOOK_DETACHED;
        }

        peak_general_controller_observe_pending_for_trace_unlocked(i, now);

        candidates[count] = (PeakGeneralBatchCandidate){
            .hook_id = i,
            .listener = array_listener[i],
            .operation = operation,
            .stable_state = stable_state,
            .retry_count = peak_hook_retry_count != NULL ? peak_hook_retry_count[i] : 0,
            .last_retry_status = peak_hook_last_retry_status != NULL
                                      ? peak_hook_last_retry_status[i]
                                      : PEAK_DETACH_STATUS_SAFE,
            .pending_age_s =
                peak_general_controller_pending_age_for_trace_unlocked(i, now)
        };
        requests[count] = (PeakDetachRequest){
            .hook_id = i,
            .symbol_name = peak_hook_strings != NULL ? peak_hook_strings[i] : NULL,
            .function_address = hook_address[i],
            .interceptor = interceptor,
            .listener = array_listener[i],
            .operation = operation
        };
        if (operation == PEAK_DETACH_OPERATION_REATTACH &&
            requests[count].function_address != NULL) {
            peak_gum_target_attach_plan(requests[count].function_address,
                                        &candidates[count].attach_plan);
            requests[count].blocked_pc_start =
                candidates[count].attach_plan.mutation_guard_size > 0
                    ? candidates[count].attach_plan.mutation_address
                    : NULL;
            requests[count].blocked_pc_size =
                candidates[count].attach_plan.mutation_guard_size;
        }
        last_selected = i;
        selected_any = TRUE;
        count++;
    }

    if (selected_any && total > 0) {
        peak_general_controller_batch_cursor = (last_selected + 1) % total;
    }

    return count;
}

static gboolean
peak_general_controller_process_pending_batch_unlocked(void)
{
    PeakGeneralBatchCandidate candidates[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    PeakDetachRequest requests[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    PeakDetachBatchResult results[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    size_t prepared_count = 0;
    double now = peak_second();
    double stop_window_us = 0.0;
    unsigned int batch_id = 0;
    PeakDetachStatus batch_status = PEAK_DETACH_STATUS_ERROR;
    gboolean mutation_ok[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    GumAttachReturn attach_status[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    size_t candidate_count =
        peak_general_controller_collect_batch_unlocked(
            now,
            candidates,
            requests,
            PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES);

    if (candidate_count == 0 || !peak_gum_module_mutation_try_begin()) {
        return FALSE;
    }
    batch_id = peak_general_controller_allocate_batch_id_unlocked();
    for (size_t i = 0; i < candidate_count; i++) {
        mutation_ok[i] = TRUE;
        attach_status[i] = GUM_ATTACH_OK;
    }

    (void)peak_detach_controller_prepare_hook_mutation_batch(requests,
                                                             candidate_count,
                                                             results,
                                                             &prepared_count,
                                                             &batch_status);
    for (size_t i = 0; i < candidate_count; i++) {
        size_t hook_id = candidates[i].hook_id;

        if (!results[i].prepared) {
            continue;
        }

        if (candidates[i].operation == PEAK_DETACH_OPERATION_DETACH) {
            peak_general_controller_set_state_unlocked(hook_id,
                                                       PEAK_HOOK_DETACHING);
            if (!results[i].uses_physical_patch) {
                if (!peak_general_listener_prepare_fast_detach(
                        interceptor,
                        hook_address[hook_id],
                        candidates[i].listener)) {
                    peak_detach_controller_abort_after_failed_finish(
                        "Gum fast batch detach preparation",
                        PEAK_DETACH_STATUS_ERROR);
                    _exit(128);
                }
                gum_interceptor_begin_transaction(interceptor);
                gum_interceptor_detach(interceptor, candidates[i].listener);
                gum_interceptor_end_transaction(interceptor);
                array_listener_gum_detached[hook_id] = TRUE;
                array_listener_gum_detach_flushed[hook_id] =
                    peak_general_controller_flush_teardown();
                if (!array_listener_gum_detach_flushed[hook_id]) {
                    g_printerr("[peak] Gum detach for hook %lu (%s) did not flush; reattach disabled for this hook\n",
                               (unsigned long)hook_id,
                               peak_hook_strings[hook_id] != NULL ?
                                   peak_hook_strings[hook_id] : "<unknown>");
                }
            }
        } else {
            peak_general_controller_set_state_unlocked(hook_id,
                                                       PEAK_HOOK_REATTACHING);
            if (!results[i].uses_physical_patch) {
                gum_interceptor_begin_transaction(interceptor);
                attach_status[i] =
                    peak_general_listener_gum_attach_target(
                        interceptor,
                        hook_address[hook_id],
                        array_listener[hook_id],
                        &candidates[i].attach_plan);
                gum_interceptor_end_transaction(interceptor);
                mutation_ok[i] = attach_status[i] == GUM_ATTACH_OK;
            }
        }
    }

    if (prepared_count > 0) {
        PeakDetachStatus finish_status = PEAK_DETACH_STATUS_ERROR;

        if (!peak_detach_controller_finish_hook_mutation_batch(&finish_status)) {
            peak_detach_controller_abort_after_failed_finish("batch finish",
                                                            finish_status);
        }
        stop_window_us = peak_detach_controller_last_stop_window_us();
        peak_gum_module_mutation_end();

        /* The controller has released peers. Share one append stream for
         * these rows and close it before retry handling can emit its own. */
        FILE* trace = peak_general_controller_trace_open();
        for (size_t i = 0; i < candidate_count; i++) {
            if (!results[i].prepared) {
                continue;
            }
            if (candidates[i].operation == PEAK_DETACH_OPERATION_DETACH) {
                array_listener_detached[candidates[i].hook_id] = TRUE;
                peak_general_listener_note_detach_success_unlocked(
                    candidates[i].hook_id,
                    peak_second());
                peak_general_listener_note_detach_profile_seconds_unlocked(
                    candidates[i].hook_id);
                peak_general_controller_set_state_unlocked(candidates[i].hook_id,
                                                           PEAK_HOOK_DETACHED);
                peak_general_controller_trace_mutation_row(
                    trace,
                    candidates[i].hook_id,
                    candidates[i].operation,
                    "success",
                    results[i].uses_physical_patch,
                    finish_status,
                    candidates[i].retry_count,
                    candidates[i].pending_age_s,
                    (unsigned int)candidate_count,
                    stop_window_us,
                    batch_id,
                    candidates[i].last_retry_status,
                    NULL);
                peak_general_controller_reset_retry_unlocked(candidates[i].hook_id);
                continue;
            }

            if (!mutation_ok[i]) {
                g_printerr("[peak] Gum reattach failed for hook %lu (%s), status=%d\n",
                           (unsigned long)candidates[i].hook_id,
                           peak_hook_strings[candidates[i].hook_id] != NULL ?
                               peak_hook_strings[candidates[i].hook_id] : "<unknown>",
                           attach_status[i]);
                peak_general_controller_trace_mutation_row(
                    trace,
                    candidates[i].hook_id,
                    candidates[i].operation,
                    "gum-failed",
                    results[i].uses_physical_patch,
                    finish_status,
                    candidates[i].retry_count,
                    candidates[i].pending_age_s,
                    (unsigned int)candidate_count,
                    stop_window_us,
                    batch_id,
                    candidates[i].last_retry_status,
                    NULL);
                peak_general_controller_reset_retry_unlocked(candidates[i].hook_id);
                peak_general_controller_set_state_unlocked(candidates[i].hook_id,
                                                           PEAK_HOOK_DETACHED);
                continue;
            }

            array_listener_gum_detached[candidates[i].hook_id] = FALSE;
            array_listener_gum_detach_flushed[candidates[i].hook_id] = TRUE;
            array_listener_reattached[candidates[i].hook_id] = TRUE;
            peak_general_controller_set_state_unlocked(candidates[i].hook_id,
                                                       PEAK_HOOK_ATTACHED);
            peak_general_listener_note_reattach_success_unlocked(
                candidates[i].hook_id);
            peak_general_controller_trace_mutation_row(
                trace,
                candidates[i].hook_id,
                candidates[i].operation,
                "success",
                results[i].uses_physical_patch,
                finish_status,
                candidates[i].retry_count,
                candidates[i].pending_age_s,
                (unsigned int)candidate_count,
                stop_window_us,
                batch_id,
                candidates[i].last_retry_status,
                NULL);
            peak_general_controller_reset_retry_unlocked(candidates[i].hook_id);
        }
        peak_general_controller_trace_close(trace);
    } else {
        peak_gum_module_mutation_end();
    }

    for (size_t i = 0; i < candidate_count; i++) {
        size_t hook_id = candidates[i].hook_id;

        if (results[i].prepared) {
            continue;
        }

        peak_general_controller_handle_prepare_failure_unlocked(
            hook_id,
            candidates[i].stable_state,
            results[i].status, TRUE);
        peak_general_controller_trace_mutation_detail(
            hook_id,
            candidates[i].operation,
            "prepare-failed",
            FALSE,
            results[i].status,
            peak_hook_retry_count != NULL ? peak_hook_retry_count[hook_id] : 0,
            candidates[i].pending_age_s,
            (unsigned int)candidate_count,
            stop_window_us,
            batch_id,
            peak_hook_last_retry_status != NULL
                ? peak_hook_last_retry_status[hook_id]
                : PEAK_DETACH_STATUS_SAFE,
            NULL);
    }

    return prepared_count > 0;
}

static gboolean
peak_general_listener_take_detach_count_request(
    PeakGeneralListener* listener)
{
    unsigned long long control =
        atomic_load_explicit(&listener->callback_hook_control,
                             memory_order_acquire);
    if (peak_general_listener_callback_hook_state(control) !=
            PEAK_HOOK_ATTACHED ||
        (control & PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) == 0) {
        return FALSE;
    }

    unsigned long long desired =
        control & ~PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT;
    return atomic_compare_exchange_strong_explicit(
        &listener->callback_hook_control,
        &control,
        desired,
        memory_order_acq_rel,
        memory_order_relaxed);
}

static void
peak_general_controller_publish_detach_count_requests_unlocked(void)
{
    if (array_listener == NULL) {
        return;
    }

    for (size_t hook_id = 0; hook_id < peak_hook_address_count; hook_id++) {
        if (array_listener[hook_id] == NULL) {
            continue;
        }

        PeakGeneralListener* listener =
            PEAKGENERAL_LISTENER(array_listener[hook_id]);
        if (!peak_general_listener_take_detach_count_request(listener)) {
            continue;
        }

        gulong total_num_calls;
        g_mutex_lock(&listener->retired_mutex);
        total_num_calls = listener->retired_num_calls;
        for (size_t thread_id = 0;
             thread_id < listener->fast_stats_capacity;
             thread_id++) {
            total_num_calls += peak_general_listener_num_calls_load(
                peak_general_listener_num_calls_slot(listener, thread_id));
        }
        g_mutex_unlock(&listener->retired_mutex);

        (void)peak_general_listener_request_detach_with_context_unlocked(
            hook_id,
            PEAK_HOOK_REQUEST_SOURCE_DETACH_COUNT,
            total_num_calls,
            0.0,
            0.0,
            peak_second() - peak_main_time,
            0.0);
    }
}

static gboolean
peak_general_controller_process_pending_unlocked(pthread_t controller_tid,
                                                 pthread_t* tid_keys,
                                                 size_t* mapped_ids,
                                                 int* pause_session_ids,
                                                 int* pause_status)
{
    gboolean did_work = FALSE;
    double now = peak_second();

    if (peak_general_controller_mpi_finalize_requested()) {
        return FALSE;
    }

    peak_general_controller_publish_detach_count_requests_unlocked();

    if (peak_detach_controller_strict_batch_supported()) {
        (void)controller_tid;
        (void)tid_keys;
        (void)mapped_ids;
        (void)pause_session_ids;
        (void)pause_status;
        return peak_general_controller_process_pending_batch_unlocked();
    }

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        gboolean snapshot_complete = FALSE;
        size_t snapshot_count;

        if (peak_hook_states == NULL ||
            (peak_hook_states[i] != PEAK_HOOK_DETACH_REQUESTED &&
             peak_hook_states[i] != PEAK_HOOK_REATTACH_REQUESTED)) {
            continue;
        }
        if (!peak_general_controller_pending_ready_unlocked(i, now)) {
            continue;
        }

        snapshot_count = pthread_listener_snapshot_threads(tid_keys,
                                                           mapped_ids,
                                                           peak_max_num_threads,
                                                           &snapshot_complete);
        for (size_t s = 0; s < snapshot_count; s++) {
            pause_session_ids[s] = -1;
            pause_status[s] = -1;
        }

        if (peak_hook_states[i] == PEAK_HOOK_DETACH_REQUESTED) {
            did_work |= peak_general_controller_detach_if_requested_unlocked(i,
                                                                            array_listener[i],
                                                                            controller_tid,
                                                                            tid_keys,
                                                                            mapped_ids,
                                                                            pause_session_ids,
                                                                            pause_status,
                                                                            snapshot_count,
                                                                            snapshot_complete);
        } else if (peak_hook_states[i] == PEAK_HOOK_REATTACH_REQUESTED) {
            did_work |= peak_general_controller_reattach_if_requested_unlocked(i,
                                                                              controller_tid,
                                                                              tid_keys,
                                                                              mapped_ids,
                                                                              pause_session_ids,
                                                                              pause_status,
                                                                              snapshot_count,
                                                                              snapshot_complete);
        }
    }

    return did_work;
}

gboolean
peak_general_listener_controller_drain(unsigned int timeout_ms)
{
    if (interceptor == NULL ||
        peak_hook_states == NULL ||
        peak_hook_address_count == 0) {
        return TRUE;
    }

    if (peak_general_controller_mpi_finalize_requested()) {
        return TRUE;
    }

#ifdef PEAK_HAVE_FORK_PROFILE
    if (fork_start_time > 0) {
        /* The fork caller may have a small application stack. Let the new
         * controller perform mutations on its own stack, including at
         * child shutdown. The caller only observes completion. */
        double deadline = peak_second() + ((double)timeout_ms / 1000.0);
        for (;;) {
            int locked = pthread_mutex_trylock(&lock);
            if (locked == 0) {
                gboolean pending = peak_general_controller_has_pending_unlocked();
                pthread_mutex_unlock(&lock);
                if (!pending)
                    return TRUE;
            } else if (locked != EBUSY) {
                return FALSE;
            }
            if (peak_second() >= deadline)
                return FALSE;
            peak_general_listener_controller_wake();
            usleep(1000);
        }
    }
#endif

    pthread_t controller_tid = pthread_self();
    pthread_t* tid_keys = g_new0(pthread_t, peak_max_num_threads);
    size_t* mapped_ids = g_new0(size_t, peak_max_num_threads);
    int* pause_session_ids = g_new0(int, peak_max_num_threads);
    int* pause_status = g_new0(int, peak_max_num_threads);
    double deadline = peak_second() + ((double)timeout_ms / 1000.0);
    gboolean drained = FALSE;

    peak_general_listener_fast_ignore_current_thread();
    gum_interceptor_ignore_current_thread(interceptor);

    for (;;) {
        gboolean pending;

        (void)pthread_listener_reclaim_detached_slots();
        pthread_mutex_lock(&lock);
        (void)peak_general_controller_process_pending_unlocked(controller_tid,
                                                               tid_keys,
                                                               mapped_ids,
                                                               pause_session_ids,
                                                               pause_status);
        pending = peak_general_controller_has_pending_unlocked();
        pthread_mutex_unlock(&lock);

        if (!pending) {
            drained = TRUE;
            break;
        }
        if (peak_second() >= deadline) {
            break;
        }

        peak_general_listener_controller_wake();
        usleep(1000);
    }

    g_free(pause_status);
    g_free(pause_session_ids);
    g_free(mapped_ids);
    g_free(tid_keys);

    gum_interceptor_unignore_current_thread(interceptor);
    peak_general_listener_fast_unignore_current_thread();

    return drained;
}

static void*
peak_general_controller_thread_main(void* arg)
{
    (void)arg;
    peak_general_listener_exclude_current_thread();

    pthread_t controller_tid = pthread_self();
    pthread_t* tid_keys = g_new0(pthread_t, peak_max_num_threads);
    size_t* mapped_ids = g_new0(size_t, peak_max_num_threads);
    int* pause_session_ids = g_new0(int, peak_max_num_threads);
    int* pause_status = g_new0(int, peak_max_num_threads);

    /* Queued loader/JIT work belongs to the process that discovered it. */
    gboolean drain_providers = TRUE;
#ifdef PEAK_HAVE_FORK_PROFILE
    drain_providers = fork_start_time == 0;
#endif
    general_controller_owner_thread = pthread_self();
    atomic_store(&general_controller_owner_known, TRUE);

    peak_general_listener_fast_ignore_current_thread();
    gum_interceptor_ignore_current_thread(interceptor);

    for (;;) {
        gboolean should_run;
        int expected_wake_sequence;

        pthread_mutex_lock(&general_controller_wake_mutex);
        should_run = general_controller_running;
        pthread_mutex_unlock(&general_controller_wake_mutex);
        if (!should_run) {
            double deadline =
                peak_second() +
                ((double)peak_general_controller_shutdown_drain_ms() / 1000.0);
            while (drain_providers && peak_jit_provider_drain_pending()) {
                if (peak_second() >= deadline) {
                    (void)peak_jit_provider_drain_pending_force_not_exec_timeout();
                    break;
                }
                usleep(1000);
            }
            break;
        }

        expected_wake_sequence =
            atomic_load_explicit(&general_controller_wake_sequence,
                                 memory_order_acquire);

#ifdef PEAK_HAVE_FORK_PROFILE
        if (!drain_providers &&
            (peak_fork_report_immediate_exit() || peak_fork_report_after_thread_exit()))
            break;
#endif

        (void)pthread_listener_reclaim_detached_slots();
        pthread_mutex_lock(&lock);
        (void)peak_general_controller_process_pending_unlocked(controller_tid,
                                                               tid_keys,
                                                               mapped_ids,
                                                               pause_session_ids,
                                                               pause_status);
        pthread_mutex_unlock(&lock);

        if (drain_providers) {
            dlopen_interceptor_drain_dynamic_attach_queue();
            peak_jit_provider_drain_pending();
        }

        pthread_mutex_lock(&general_controller_wake_mutex);
        should_run = general_controller_running;
        pthread_mutex_unlock(&general_controller_wake_mutex);
        if (should_run) {
            peak_general_listener_controller_wait(expected_wake_sequence);
        }
    }

    gum_interceptor_unignore_current_thread(interceptor);
    peak_general_listener_fast_unignore_current_thread();
    atomic_store(&general_controller_owner_known, FALSE);

    g_free(pause_status);
    g_free(pause_session_ids);
    g_free(mapped_ids);
    g_free(tid_keys);

    return NULL;
}

gboolean
peak_general_listener_controller_start(void)
{
    pthread_mutex_lock(&general_controller_wake_mutex);
    if (!general_controller_thread_started) {
        general_controller_running = TRUE;
        if (pthread_listener_create_helper(&general_controller_thread,
                                           peak_general_controller_thread_main, NULL) == 0) {
            general_controller_thread_started = TRUE;
        } else {
            general_controller_running = FALSE;
            g_printerr("[peak] failed to start general detach controller thread\n");
        }
    }
    gboolean started = general_controller_thread_started;
    pthread_mutex_unlock(&general_controller_wake_mutex);
    return started;
}

void
peak_general_listener_controller_stop(void)
{
    gboolean should_join;
    pthread_t thread;
    unsigned int shutdown_drain_ms =
        peak_general_controller_shutdown_drain_ms();

    if (!peak_general_listener_controller_drain(shutdown_drain_ms)) {
        g_printerr("[peak] timed out draining pending target hook detach/reattach requests before controller shutdown\n");
    }

    pthread_mutex_lock(&general_controller_wake_mutex);
    should_join = general_controller_thread_started;
    if (should_join) {
        general_controller_running = FALSE;
        thread = general_controller_thread;
    }
    pthread_mutex_unlock(&general_controller_wake_mutex);

    if (should_join) {
        peak_general_listener_controller_wake();
        pthread_join(thread, NULL);
        pthread_mutex_lock(&general_controller_wake_mutex);
        general_controller_thread_started = FALSE;
        pthread_mutex_unlock(&general_controller_wake_mutex);
    }
}
/* Heartbeat policy. */

typedef struct {
    gulong calls;
    gboolean attached;
} SampledRecentBaseline;

static double
peak_heartbeat_recent_rate(gulong calls, gulong previous, double elapsed)
{
    gulong delta = calls >= previous ? calls - previous : calls;
    return ((double)delta * peak_general_overhead) / elapsed;
}

/* Sort global reattach candidates by ascending rate. */
static int compare_rate_inc(const void* a, const void* b) {
    const OverheadEntry* x = (const OverheadEntry*)a;
    const OverheadEntry* y = (const OverheadEntry*)b;

    if (x->rate < y->rate) return -1;
    if (x->rate > y->rate) return 1;

    /* Prefer the smaller historical projection when rates tie. */
    if (x->ratio < y->ratio) return -1;
    if (x->ratio > y->ratio) return 1;
    if (x->index < y->index) return -1;
    if (x->index > y->index) return 1;
    return 0;
}

static inline double clipd(double x, double lo, double hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static inline gulong
peak_general_listener_num_calls_load(const gulong* slot)
{
    return __atomic_load_n(slot, __ATOMIC_RELAXED);
}

static inline gulong
peak_general_listener_num_calls_increment(PeakGeneralListener* listener,
                                           gulong* slot)
{
    /*
     * Each padded slot has exactly one callback-thread writer.  The
     * controller only observes it, so a locked atomic RMW is unnecessary:
     * relaxed atomic load/store retains race-free snapshots without forcing
     * cache-line ownership through the global coherency point on every call.
     */
    gulong next = __atomic_load_n(slot, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(slot, next, __ATOMIC_RELAXED);
    if (G_UNLIKELY(next == 1)) {
        /* Publish the first live count to the heartbeat. The marker also
         * covers counts subsequently moved into the retired aggregate. */
        atomic_store_explicit(&listener->calls_seen, 1, memory_order_release);
    }
    return next;
}

static void
peak_general_listener_reset_timing(PeakGeneralListener* listener, size_t slot)
{
    atomic_store_explicit(peak_general_listener_total_time_slot(listener, slot),
                          0.0, memory_order_relaxed);
    atomic_store_explicit(peak_general_listener_exclusive_time_slot(listener, slot),
                          0.0, memory_order_relaxed);
    atomic_store_explicit(peak_general_listener_max_time_slot(listener, slot),
                          0.0f, memory_order_relaxed);
    atomic_store_explicit(peak_general_listener_min_time_slot(listener, slot),
                          0.0f, memory_order_relaxed);
    atomic_store_explicit(peak_general_listener_timed_calls_slot(listener, slot),
                          0, memory_order_relaxed);
}

static gboolean
peak_general_listener_retire_listener_slot(PeakGeneralListener* listener,
                                           size_t slot)
{
    if (listener == NULL || slot >= listener->fast_stats_capacity) {
        return TRUE;
    }

    gulong* calls_slot = peak_general_listener_num_calls_slot(listener, slot);
    gulong calls = peak_general_listener_num_calls_load(calls_slot);
    gulong timed_calls = atomic_load_explicit(
        peak_general_listener_timed_calls_slot(listener, slot),
        memory_order_relaxed);
    gdouble total = atomic_load_explicit(
        peak_general_listener_total_time_slot(listener, slot),
        memory_order_relaxed);
    gdouble exclusive = atomic_load_explicit(
        peak_general_listener_exclusive_time_slot(listener, slot),
        memory_order_relaxed);
    gfloat maximum = atomic_load_explicit(
        peak_general_listener_max_time_slot(listener, slot),
        memory_order_relaxed);
    gfloat minimum = atomic_load_explicit(
        peak_general_listener_min_time_slot(listener, slot),
        memory_order_relaxed);

    /* The exiting thread is this slot's only callback writer.  Publish its
     * completed contribution before clearing the slot for a future thread. */
    /* This mutex is also held by report composition while it reads both the
     * retired accumulator and every active slot.  Thus a report observes
     * either the pre-retirement slot or the post-retirement accumulator, but
     * never both and never neither. */
    g_mutex_lock(&listener->retired_mutex);
    if (calls != 0) {
        listener->retired_num_calls += calls;
        if (listener->retired_thread_count != G_MAXULONG) {
            listener->retired_thread_count++;
        }
    }
    listener->retired_timing_partial |= calls != timed_calls;
    if (timed_calls != 0) {
        if (listener->retired_timed_thread_count != G_MAXULONG) {
            listener->retired_timed_thread_count++;
        }
        listener->retired_total_time += total;
        listener->retired_exclusive_time += exclusive;
        if (total > listener->retired_max_total_time) {
            listener->retired_max_total_time = total;
        }
        if (total < listener->retired_min_total_time ||
            listener->retired_timed_thread_count == 1) {
            listener->retired_min_total_time = total;
        }
        if (maximum > listener->retired_max_time) {
            listener->retired_max_time = maximum;
        }
        if (minimum < listener->retired_min_time ||
            listener->retired_timed_thread_count == 1) {
            listener->retired_min_time = minimum;
        }
    }

    __atomic_store_n(calls_slot, 0, __ATOMIC_RELAXED);
    peak_general_listener_reset_timing(listener, slot);
    gboolean checkpoint_reset_safe = TRUE;
    if (listener->checkpoint_shadow != NULL) {
        PeakGeneralListenerCheckpointShadow* shadow =
            &listener->checkpoint_shadow[slot];
        gulong sequence = atomic_load_explicit(&shadow->sequence,
                                               memory_order_acquire);
        /* Preserve a monotonically advancing seqlock generation.  Resetting
         * to zero would let an exec-checkpoint reader accept an ABA copy. */
        if ((sequence & 1UL) == 0 &&
            atomic_compare_exchange_strong_explicit(&shadow->sequence,
                                                    &sequence,
                                                    sequence + 1UL,
                                                    memory_order_acquire,
                                                    memory_order_relaxed)) {
            shadow->completed_calls = 0;
            shadow->total_time = 0.0;
            shadow->exclusive_time = 0.0;
            shadow->max_time = 0.0f;
            shadow->min_time = 0.0f;
            atomic_store_explicit(&shadow->invalid, 0, memory_order_relaxed);
            atomic_store_explicit(&shadow->sequence,
                                  sequence + 2UL,
                                  memory_order_release);
        } else {
            checkpoint_reset_safe = FALSE;
        }
    }
    g_mutex_unlock(&listener->retired_mutex);
    return checkpoint_reset_safe;
}

gboolean
peak_general_listener_retire_current_thread_slot(size_t slot)
{
    gboolean reusable = TRUE;
    /* array_listener ownership changes only under the controller lock. */
    pthread_mutex_lock(&lock);
    if (array_listener != NULL && hook_address != NULL) {
        for (size_t i = 0; i < peak_hook_address_count; i++) {
            if (hook_address[i] != NULL && array_listener[i] != NULL) {
                if (!peak_general_listener_retire_listener_slot(
                        PEAKGENERAL_LISTENER(array_listener[i]), slot)) {
                    reusable = FALSE;
                }
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return reusable;
}

/* The caller must exclude slot retirement while summing the transferred
 * counts and the live slots. Retirement holds both lock and retired_mutex. */
static inline gulong
peak_general_listener_total_calls_prefix_unlocked(
    PeakGeneralListener* listener, size_t slot_limit)
{
    gulong calls = listener->retired_num_calls;
    size_t limit = MIN(slot_limit, listener->fast_stats_capacity);
    for (size_t index = 0; index < limit; index++) {
        calls += peak_general_listener_num_calls_load(
            peak_general_listener_num_calls_slot(listener, index));
    }
    return calls;
}

static gulong
peak_general_listener_total_calls(PeakGeneralListener* listener)
{
    if (listener == NULL)
        return 0;

    g_mutex_lock(&listener->retired_mutex);
    gulong calls =
        peak_general_listener_total_calls_prefix_unlocked(listener, SIZE_MAX);
    g_mutex_unlock(&listener->retired_mutex);
    return calls;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
PEAK_API gulong
peak_general_listener_test_total_calls(PeakGeneralListener* listener)
{
    return peak_general_listener_total_calls(listener);
}
#endif

static double
peak_general_listener_profile_seconds_for_calls_unlocked(size_t hook_id,
                                                         gulong calls)
{
    double profile_seconds = (double)calls * peak_general_overhead;

    if (heartbeat_overhead != NULL && hook_id < peak_hook_address_count) {
        profile_seconds += heartbeat_overhead[hook_id];
    }
    return profile_seconds;
}

static double
peak_general_listener_profile_seconds_at_boundary(void)
{
    double profile_seconds = 0.0;

    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (hook_address == NULL ||
            array_listener == NULL ||
            !hook_address[i] ||
            array_listener[i] == NULL) {
            continue;
        }

        PeakGeneralListener* pg_listener =
            PEAKGENERAL_LISTENER(array_listener[i]);
        gulong total_calls = peak_general_listener_total_calls(pg_listener);
        if (total_calls != 0 &&
            profile_seconds <=
                DBL_MAX - ((double)total_calls * peak_general_overhead)) {
            profile_seconds += (double)total_calls * peak_general_overhead;
        }
    }
    pthread_mutex_unlock(&lock);

    double heartbeat_profile_seconds =
        peak_general_listener_report_heartbeat_overhead_seconds();
    if (peak_general_listener_positive_finite(heartbeat_profile_seconds) &&
        profile_seconds <= DBL_MAX - heartbeat_profile_seconds) {
        profile_seconds += heartbeat_profile_seconds;
    }

    return profile_seconds;
}

void
peak_general_listener_freeze_final_report_snapshot(void)
{
    PeakDetachAccountingSnapshot accounting;
    PeakFinalReportSnapshot snapshot = {0};
    double control_risk_seconds;
    double profile_control_risk_seconds = DBL_MAX;

    snapshot.accounting_valid =
        peak_general_listener_runtime_accounting_snapshot(&accounting);
    snapshot.valid = TRUE;
    snapshot.local_ranks = peak_general_listener_local_mpi_ranks();
    snapshot.stop_window_count =
        peak_general_listener_control_window_count_since_heartbeat(
            &accounting);
    snapshot.failed_stop_window_count =
        peak_general_listener_failed_window_count_since_heartbeat(
            &accounting);
    snapshot.elapsed_seconds = peak_main_time;
    snapshot.profile_seconds =
        peak_general_listener_profile_seconds_at_boundary();
    snapshot.control_seconds =
        (double)peak_general_listener_control_wall_ns_since_heartbeat(
            &accounting) / 1e9;
    snapshot.management_seconds =
        peak_general_listener_management_cpu_seconds();
    control_risk_seconds =
        peak_general_listener_control_risk_seconds(snapshot.control_seconds);
    (void)peak_general_listener_add_nonnegative_finite(
        snapshot.profile_seconds,
        control_risk_seconds,
        &profile_control_risk_seconds);
    snapshot.control_risk_seconds = control_risk_seconds;
    snapshot.profile_control_risk_seconds = profile_control_risk_seconds;
    if (snapshot.elapsed_seconds > 0.0) {
        snapshot.profile_ratio =
            snapshot.profile_seconds / snapshot.elapsed_seconds;
        snapshot.control_ratio =
            snapshot.control_seconds / snapshot.elapsed_seconds;
        snapshot.profile_control_risk_ratio =
            profile_control_risk_seconds / snapshot.elapsed_seconds;
        snapshot.control_risk_ratio =
            control_risk_seconds / snapshot.elapsed_seconds;
        snapshot.ratio =
            (snapshot.profile_seconds + snapshot.control_seconds) /
            snapshot.elapsed_seconds;
        snapshot.management_ratio =
            snapshot.management_seconds / snapshot.elapsed_seconds;
    }

    peak_general_listener_final_report_snapshot = snapshot;
}

static void
peak_general_listener_cache_hook_sample_unlocked(size_t hook_id,
                                                 gulong calls,
                                                 double profile_seconds)
{
    if (hook_id >= peak_hook_address_count ||
        peak_hook_cached_sample_calls == NULL ||
        peak_hook_cached_sample_profile_seconds == NULL ||
        peak_hook_cached_sample_valid == NULL) {
        return;
    }

    peak_hook_cached_sample_calls[hook_id] = calls;
    peak_hook_cached_sample_profile_seconds[hook_id] = profile_seconds;
    peak_hook_cached_sample_valid[hook_id] = TRUE;
}

static gboolean
peak_general_listener_try_hook_sample_cache_unlocked(
    size_t hook_id,
    gulong* calls_out,
    double* profile_seconds_out)
{
    if (hook_id >= peak_hook_address_count ||
        peak_hook_cached_sample_calls == NULL ||
        peak_hook_cached_sample_profile_seconds == NULL ||
        peak_hook_cached_sample_valid == NULL ||
        !peak_hook_cached_sample_valid[hook_id]) {
        return FALSE;
    }

    if (calls_out != NULL) {
        *calls_out = peak_hook_cached_sample_calls[hook_id];
    }
    if (profile_seconds_out != NULL) {
        *profile_seconds_out =
            peak_hook_cached_sample_profile_seconds[hook_id];
    }
    return TRUE;
}

static gboolean
peak_general_listener_refresh_hook_sample_cache_unlocked(
    size_t hook_id,
    size_t slot_limit,
    gulong* calls_out,
    double* profile_seconds_out)
{
    if (hook_id >= peak_hook_address_count ||
        hook_address == NULL ||
        array_listener == NULL ||
        hook_address[hook_id] == NULL ||
        array_listener[hook_id] == NULL) {
        return FALSE;
    }

    /* The caller holds lock, which also serializes slot retirement. */
    gulong total_num_calls = 0;
    /* Published slots hold PeakGeneralListener objects. Only the heartbeat
     * passes a bounded slot limit and may skip an untouched listener. */
    PeakGeneralListener* pg_listener = (PeakGeneralListener*)array_listener[hook_id];
    if (slot_limit == SIZE_MAX ||
        atomic_load_explicit(&pg_listener->calls_seen, memory_order_acquire)) {
        total_num_calls =
            peak_general_listener_total_calls_prefix_unlocked(pg_listener,
                                                              slot_limit);
    }

    double profile_seconds =
        peak_general_listener_profile_seconds_for_calls_unlocked(
            hook_id,
            total_num_calls);
    peak_general_listener_cache_hook_sample_unlocked(hook_id,
                                                     total_num_calls,
                                                     profile_seconds);
    if (calls_out != NULL) {
        *calls_out = total_num_calls;
    }
    if (profile_seconds_out != NULL) {
        *profile_seconds_out = profile_seconds;
    }
    return TRUE;
}

static gboolean
peak_general_listener_heartbeat_sample_can_reuse_cache_unlocked(
    size_t hook_id)
{
    if (hook_id >= peak_hook_address_count || peak_hook_states == NULL) {
        return FALSE;
    }

    switch (peak_hook_states[hook_id]) {
        case PEAK_HOOK_DETACHED:
        case PEAK_HOOK_REATTACH_REQUESTED:
            return TRUE;
        case PEAK_HOOK_REATTACHING:
            /*
             * The controller has entered the physical reattach path. Keep
             * scanning so the first attached sample is seeded from live slots.
             */
            return FALSE;
        default:
            return FALSE;
    }
}

static struct timespec
peak_heartbeat_deadline_after(struct timespec start, uint64_t ns)
{
    start.tv_sec += ns / UINT64_C(1000000000);
    start.tv_nsec += (long)(ns % UINT64_C(1000000000));
    if (start.tv_nsec >= 1000000000L) {
        start.tv_sec++;
        start.tv_nsec -= 1000000000L;
    }
    return start;
}

#ifdef HAVE_MPI
/* Called with heartbeat_mutex held. A signal or wait error ends the
 * heartbeat wait immediately, just as at the ordinary deadline. */
static int
peak_heartbeat_probe_sleep(PeakMpiClockSampler* sampler,
                           struct timespec realtime_start, uint64_t sleep_ns,
                           double wait_start, double tolerance)
{
    unsigned probes = peak_mpi_active_clock_probe_count(sleep_ns);
    sampler->incomplete = true;
    sampler->expected_end = wait_start + (double)sleep_ns * 1e-9;
    sampler->tolerance = tolerance;

    sampler->start = peak_second();
    sampler->raw_start =
        peak_mpi_active_clock_blocked_seconds(peak_main_time, &sampler->start);
    if (sampler->raw_start < 0.0 ||
        sampler->start - wait_start > tolerance)
        return ETIMEDOUT;

    sampler->next_probe_sleep = wait_start + PEAK_MPI_CLOCK_PROBE_INTERVAL_NS * 1e-9;
    unsigned open_probes = 0;
    for (unsigned i = 0; i < probes; ++i) {
        uint64_t offset =
            peak_mpi_active_clock_probe_offset(sampler, sleep_ns, i, probes);
        struct timespec deadline =
            peak_heartbeat_deadline_after(realtime_start, offset);
        sampler->attempted_probes++;
        int result = pthread_cond_timedwait(&heartbeat_cond, &heartbeat_mutex,
                                            &deadline);
        if (result != ETIMEDOUT || !atomic_load(&heartbeat_running))
            return result;

        double before = peak_second() - wait_start;
        int open = peak_mpi_active_clock_peek(peak_main_time);
        double after = peak_second() - wait_start;
        /* Reject the complete sample if we missed a stratum or the realtime
         * wait stopped tracking monotonic time. The heartbeat cut also
         * checks the original deadline before using the samples. */
        if (open < 0 ||
            !peak_mpi_active_clock_probe_ontime(sleep_ns, i, probes, offset, before, tolerance) ||
            !peak_mpi_active_clock_probe_ontime(sleep_ns, i, probes, offset, after, tolerance))
            return ETIMEDOUT;
        open_probes += (unsigned)open;
    }
    sampler->probes = probes;
    sampler->open_probes = open_probes;
    sampler->incomplete = false;
    return ETIMEDOUT;
}
#else
typedef struct PeakMpiClockSampler PeakMpiClockSampler;
#endif

static gboolean
peak_heartbeat_wait_us(unsigned int sleep_us, PeakMpiClockSampler* sampler)
{
    pthread_mutex_lock(&heartbeat_mutex);
    if (!atomic_load(&heartbeat_running)) {
        pthread_mutex_unlock(&heartbeat_mutex);
        return FALSE;
    }

    struct timespec start;
    clock_gettime(CLOCK_REALTIME, &start);
    uint64_t sleep_ns = (uint64_t)sleep_us * 1000;
    struct timespec deadline = peak_heartbeat_deadline_after(start, sleep_ns);
    int result = ETIMEDOUT;
#ifdef HAVE_MPI
    if (sampler) {
        sampler->probes = 0;
        sampler->incomplete = false;
        if (sleep_ns && peak_mpi_active_clock_peek(peak_main_time) >= 0) {
            double wait_start = peak_second();
            if (wait_start >= sampler->next_probe_sleep) {
                double tolerance = fmin(0.0005, sleep_us * 0.125e-6);
                result = peak_heartbeat_probe_sleep(
                    sampler, start, sleep_ns, wait_start, tolerance);
            }
        }
    }
#else
    (void)sampler;
#endif
    if (result == ETIMEDOUT && atomic_load(&heartbeat_running))
        result = pthread_cond_timedwait(&heartbeat_cond, &heartbeat_mutex, &deadline);
#ifdef HAVE_MPI
    if (sampler && result != ETIMEDOUT)
        sampler->incomplete = true;
#endif
    gboolean keep_running = atomic_load(&heartbeat_running);
    pthread_mutex_unlock(&heartbeat_mutex);
    return keep_running;
}

#ifdef HAVE_MPI
_Atomic uint64_t peak_mpi_epoch_armed;
static PeakMpiEpoch mpi_epoch;
static uint64_t mpi_epoch_nomination;

static PeakMpiEpochHook
peak_mpi_epoch_hook_unlocked(size_t hook)
{
    if (!peak_general_hook_is_published_unlocked(hook) ||
        peak_hook_states[hook] != PEAK_HOOK_ATTACHED)
        return (PeakMpiEpochHook){0};

    PeakGeneralListener* listener = PEAKGENERAL_LISTENER(array_listener[hook]);
    uint64_t control = atomic_load_explicit(&listener->callback_hook_control,
                                            memory_order_acquire);
    if (peak_general_listener_callback_hook_state(control) != PEAK_HOOK_ATTACHED ||
        (control & PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT))
        return (PeakMpiEpochHook){0};

    return (PeakMpiEpochHook){
        .hook = hook,
        .listener = listener,
        .control = control,
        .provider_generation = peak_hook_provider_generation
            ? peak_hook_provider_generation[hook] : 0
    };
}

void
peak_general_listener_mpi_epoch_completed(uint64_t nomination, unsigned attempt,
                                          unsigned kind, double now)
{
    if (pthread_mutex_trylock(&lock) != 0)
        return;

    if (nomination == atomic_load_explicit(&peak_mpi_epoch_armed, memory_order_relaxed)) {
        PeakMpiEpochHook hook = {0};
        gulong calls = 0;
        if (atomic_load_explicit(&heartbeat_running, memory_order_relaxed) &&
            !peak_general_controller_mpi_finalize_requested() &&
            thread_data.initialized && thread_data.self_mapped_valid) {
            hook = peak_mpi_epoch_hook_unlocked(mpi_epoch.nominee.hook);
            const PeakGeneralListener* listener = hook.listener;
            if (listener && listener->num_calls &&
                thread_data.self_mapped_id < listener->fast_stats_capacity) {
                calls = peak_general_listener_num_calls_load(
                    peak_general_listener_num_calls_slot(
                        (PeakGeneralListener*)listener, thread_data.self_mapped_id));
            } else {
                hook = (PeakMpiEpochHook){0};
            }
        }
        if (peak_mpi_epoch_observe(&mpi_epoch, hook, kind, attempt, now, calls))
            atomic_store_explicit(&peak_mpi_epoch_armed, 0, memory_order_relaxed);
    }
    pthread_mutex_unlock(&lock);
}
#endif

void* peak_heartbeat_monitor(void* arg) {
    PeakHeartbeatArgs* heartbeat_args = (PeakHeartbeatArgs*)arg;
    peak_general_listener_exclude_current_thread();
    unsigned int heartbeat_time = heartbeat_args->heartbeat_time;
    unsigned int check_interval = heartbeat_args->check_interval;
    unsigned int hb_min_us = heartbeat_args->hb_min_us;
    unsigned int hb_max_us = heartbeat_args->hb_max_us;
    double hb_k_err = heartbeat_args->hb_k_err;
    double hb_k_rate = heartbeat_args->hb_k_rate;
    double hb_ema_a = heartbeat_args->hb_ema_a;
    unsigned int heartbeat_counter = 0;
    const unsigned int local_mpi_ranks =
        peak_general_listener_local_mpi_ranks();

    peak_general_listener_fast_ignore_current_thread();
    gum_interceptor_ignore_current_thread(interceptor);

    OverheadEntry* entries = g_new0(OverheadEntry, peak_hook_address_count);

    gulong* calls_snapshot = g_new0(gulong, peak_hook_address_count);
    double* profile_seconds_snapshot = g_new0(double, peak_hook_address_count);
    double* lifetime_snapshot = g_new0(double, peak_hook_address_count);
    double* ratio_snapshot = g_new0(double, peak_hook_address_count);
    double* rate_snapshot = g_new0(double, peak_hook_address_count);
    gulong* previous_calls = g_new0(gulong, peak_hook_address_count);
    double* previous_time = g_new0(double, peak_hook_address_count);
    gboolean* recent_baseline_ready = g_new0(gboolean, peak_hook_address_count);

    double now0 = peak_second();
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        calls_snapshot[i] = 0;
        profile_seconds_snapshot[i] = 0.0;
        lifetime_snapshot[i] = 0.0;
        ratio_snapshot[i] = 0.0;
        rate_snapshot[i] = 0.0;
        previous_calls[i] = 0;
        previous_time[i] = now0;
        recent_baseline_ready[i] = TRUE;
    }

    /* Global heartbeat dynamics. */
    double prev_global_overhead = 0.0;
    double prev_global_time     = now0;
    double ema_global_rate      = 0.0;
    double last_reattach_check  = now0;
    PeakMpiClockSampler* active_sampler = NULL;
    SampledRecentBaseline* sampled_recent_baseline = NULL;
#ifdef HAVE_MPI
    PeakMpiClockSampler sampler = {
        .random = ((uint64_t)(now0 * 1e9) << 16) ^ (uint64_t)getpid()
    };
    if (enable_global_heartbeat)
        active_sampler = &sampler;
    PeakMpiClockResidence residence = {
        .epoch = peak_main_time, .now = peak_main_time, .match_sleep = true
    };
    double previous_active_elapsed = 0.0;
    double previous_active_blocked = -1.0;
    double previous_active_cost = 0.0;
    PeakMpiActiveClockRecent sampled_recent = {0};
    double sampled_recent_horizon = peak_mpi_active_clock_recent_horizon(
        hb_max_us * 1e-6, PEAK_MPI_CLOCK_PROBE_INTERVAL_NS * 1e-9);
    uint64_t sampled_recent_windows = 0;
    bool have_mpi_epoch_nomination = false;
    uint64_t epoch_intervals = 0, epoch_groups = 0, epoch_requests = 0;
    double reported_active_elapsed = 0.0;
    double reported_active_blocked = 0.0;
    double last_active_budget = -1.0;
#endif
    size_t heartbeat_capacity = peak_hook_address_count;
    unsigned int first_interval = heartbeat_time;
#ifdef PEAK_HAVE_FORK_PROFILE
    /* A waiting parent pays for every child's initial unobserved burst.
     * Use the shortest allowed first observation, then adapt normally. */
    if (fork_start_time > 0 && enable_global_heartbeat)
        first_interval = MIN(first_interval, MAX(hb_min_us, PEAK_HEARTBEAT_MIN_OBSERVATION_US));
#endif
    double min_detach_observation_time =
        (double)MAX(MAX(first_interval, hb_min_us),
                    PEAK_HEARTBEAT_MIN_OBSERVATION_US) / 1e6;

    if (heartbeat_time > 0) {
        unsigned int initial_sleep_us =
            (unsigned int)clipd((double)first_interval,
                                (double)hb_min_us,
                                (double)hb_max_us);
        if (!peak_heartbeat_wait_us(initial_sleep_us, active_sampler)) {
            goto cleanup;
        }
    }

    while (atomic_load(&heartbeat_running)) {
        unsigned long long management_cpu_checkpoint_ns = 0;
        gboolean management_cpu_checkpoint_valid =
            peak_general_listener_thread_cpu_ns(
                &management_cpu_checkpoint_ns);
        gboolean wake_controller = FALSE;
        heartbeat_counter++;
        double now = peak_second();
        double sampled_recent_elapsed = 0.0;
#ifdef HAVE_MPI
        /* Read at the wall cut, before a hook scan can outlive an MPI call. */
        double blocked = enable_global_heartbeat
            ? peak_mpi_active_clock_blocked_seconds(peak_main_time, &now)
            : PEAK_MPI_CLOCK_UNAVAILABLE;
        gboolean sampled_recent_valid =
            blocked >= residence.raw && now > residence.now;
        if (!sampled_recent_valid)
            sampled_recent = (PeakMpiActiveClockRecent){0};
        /* Lifetime credit uses each corrected increment immediately. */
        if (active_sampler)
            blocked = peak_mpi_active_clock_accumulate(
                &residence, active_sampler, now, blocked);
        gboolean start_sampled_recent = sampled_recent.elapsed == 0.0;
        gboolean collect_sampled_recent =
            !start_sampled_recent || sampler.applied_sleep_seconds > 0.0;
        double sampled_attached_seconds = 0.0;
#endif

        pthread_mutex_lock(&lock);
        size_t current_hook_count = peak_hook_address_count;
        pthread_mutex_unlock(&lock);
        if (current_hook_count > heartbeat_capacity) {
            size_t old_capacity = heartbeat_capacity;
            entries = g_renew(OverheadEntry, entries, current_hook_count);
            calls_snapshot = g_renew(gulong, calls_snapshot, current_hook_count);
            profile_seconds_snapshot =
                g_renew(double, profile_seconds_snapshot, current_hook_count);
            lifetime_snapshot =
                g_renew(double, lifetime_snapshot, current_hook_count);
            ratio_snapshot =
                g_renew(double, ratio_snapshot, current_hook_count);
            rate_snapshot = g_renew(double, rate_snapshot, current_hook_count);
            previous_calls = g_renew(gulong, previous_calls, current_hook_count);
            previous_time = g_renew(double, previous_time, current_hook_count);
            recent_baseline_ready =
                g_renew(gboolean, recent_baseline_ready, current_hook_count);
#ifdef HAVE_MPI
            if (sampled_recent_baseline) {
                sampled_recent_baseline = g_renew(
                    SampledRecentBaseline, sampled_recent_baseline,
                    current_hook_count);
                memset(&sampled_recent_baseline[old_capacity], 0,
                       (current_hook_count - old_capacity) *
                           sizeof(*sampled_recent_baseline));
            }
            sampled_recent_valid = FALSE;
#endif
            for (size_t i = old_capacity; i < current_hook_count; i++) {
                calls_snapshot[i] = 0;
                profile_seconds_snapshot[i] = 0.0;
                lifetime_snapshot[i] = 0.0;
                ratio_snapshot[i] = 0.0;
                rate_snapshot[i] = 0.0;
                previous_calls[i] = 0;
                previous_time[i] = now;
                recent_baseline_ready[i] = FALSE;
            }
            heartbeat_capacity = current_hook_count;
        }
#ifdef HAVE_MPI
        /* The cut that first enables sampling seeds the attachment baseline. */
        if (!sampled_recent_baseline &&
            (sampler.use_occupancy || sampler.applied_sleep_seconds > 0.0))
            sampled_recent_baseline = g_new0(SampledRecentBaseline, heartbeat_capacity);
#endif

        double total_execution_time = now - peak_main_time;
        if (total_execution_time <= 0.0) total_execution_time = 1e-12;
        double heartbeat_observation_horizon_seconds =
            (double)hb_max_us / 1e6;
        gboolean detach_observation_ready =
            total_execution_time >= min_detach_observation_time;
        gboolean scheduled_reattach_check =
            check_interval != 0 && (heartbeat_counter % check_interval) == 0;
        gboolean use_short_reattach_retry =
            detach_observation_ready && enable_reattach && check_interval != 0 &&
            (enable_per_target_heartbeat || enable_global_heartbeat) &&
            !scheduled_reattach_check && peak_use_short_reattach_retry &&
            now - last_reattach_check >= peak_reattach_cooldown_s;
        gboolean short_reattach_retry_ready = FALSE;

        double profile_spent_seconds = 0.0;
        double control_spent_seconds = 0.0;
        double spent_ratio = 0.0;
        double attached_recent_sum = 0.0;
        double attached_lifetime_sum = 0.0;
        double attached_pressure = 0.0;
        double profile_global_overhead = 0.0;
        double projected_pending_reattach_seconds = 0.0;
        uint64_t control_pause_wall_ns = 0;
        PeakDetachAccountingSnapshot detach_accounting;

#ifdef HAVE_MPI
        PeakMpiEpochHook epoch_nominee = {0};
        double epoch_nominee_rate = 0.0;
#endif
        size_t slot_limit = pthread_listener_reserved_slot_limit();
        pthread_mutex_lock(&lock);
        for (size_t i = 0; i < heartbeat_capacity; i++) {
            if (!(hook_address[i] && array_listener[i])) {
#ifdef HAVE_MPI
                if (sampled_recent_baseline) {
                    if (recent_baseline_ready[i])
                        sampled_recent_valid = FALSE;
                    sampled_recent_baseline[i].attached = FALSE;
                }
#endif
                calls_snapshot[i] = 0;
                profile_seconds_snapshot[i] = 0.0;
                lifetime_snapshot[i] = 0.0;
                ratio_snapshot[i] = 0.0;
                rate_snapshot[i] = 0.0;
                previous_calls[i] = 0;
                previous_time[i] = now;
                recent_baseline_ready[i] = FALSE;
                if (peak_hook_cached_sample_valid != NULL &&
                    i < peak_hook_address_count) {
                    peak_hook_cached_sample_valid[i] = FALSE;
                }
                continue;
            }

            gboolean attached =
                peak_general_listener_hook_is_attached_for_policy_unlocked(i);
            /* Piggyback the due check on the ordinary locked hook scan. */
            if (use_short_reattach_retry &&
                peak_hook_states != NULL &&
                peak_hook_states[i] == PEAK_HOOK_DETACHED &&
                peak_detached[i] && !peak_need_detach[i] &&
                peak_general_listener_reattach_cooldown_ready_unlocked(i, now)) {
                short_reattach_retry_ready = TRUE;
                use_short_reattach_retry = FALSE;
            }
            gulong total_num_calls = 0;
            double hook_profile_spent_seconds = 0.0;
            gboolean reuse_cached_sample =
                peak_general_listener_heartbeat_sample_can_reuse_cache_unlocked(
                    i);
            gboolean have_sample =
                reuse_cached_sample &&
                peak_general_listener_try_hook_sample_cache_unlocked(
                    i,
                    &total_num_calls,
                    &hook_profile_spent_seconds);
            if (!have_sample) {
                have_sample =
                    peak_general_listener_refresh_hook_sample_cache_unlocked(
                        i, slot_limit,
                        &total_num_calls,
                        &hook_profile_spent_seconds);
            }
            if (!have_sample) {
#ifdef HAVE_MPI
                if (collect_sampled_recent)
                    sampled_recent_valid = FALSE;
#endif
                calls_snapshot[i] = 0;
                profile_seconds_snapshot[i] = 0.0;
                lifetime_snapshot[i] = 0.0;
                ratio_snapshot[i] = 0.0;
                rate_snapshot[i] = 0.0;
                previous_calls[i] = 0;
                previous_time[i] = now;
                recent_baseline_ready[i] = FALSE;
                continue;
            }

            calls_snapshot[i] = total_num_calls;
            profile_seconds_snapshot[i] = hook_profile_spent_seconds;
            double ratio = hook_profile_spent_seconds / total_execution_time;
            lifetime_snapshot[i] = ratio;

            double recent_rate = 0.0;
            if (!reuse_cached_sample && recent_baseline_ready[i]) {
                double dt = now - previous_time[i];
                if (dt <= 1e-12) dt = 1e-12;
                recent_rate = peak_heartbeat_recent_rate(
                    total_num_calls, previous_calls[i], dt);
            }
            rate_snapshot[i] = recent_rate;
            ratio_snapshot[i] = ratio;

#ifdef HAVE_MPI
            if (sampled_recent_baseline) {
                SampledRecentBaseline* baseline = &sampled_recent_baseline[i];
                if (collect_sampled_recent) {
                    if (start_sampled_recent)
                        baseline->calls = previous_calls[i];
                    if (attached != baseline->attached || !recent_baseline_ready[i] ||
                        total_num_calls < previous_calls[i] ||
                        (attached && reuse_cached_sample))
                        sampled_recent_valid = FALSE;
                    if (attached && sampled_recent_valid)
                        sampled_attached_seconds +=
                            (double)(total_num_calls - baseline->calls) * peak_general_overhead;
                }
                baseline->attached = attached;
            }
#endif
            previous_calls[i] = total_num_calls;
            previous_time[i] = now;
            recent_baseline_ready[i] = TRUE;
            profile_spent_seconds += hook_profile_spent_seconds;

            if (attached) {
#ifdef HAVE_MPI
                if (blocked >= 0.0 && total_num_calls >= PEAK_GLOBAL_DETACH_MIN_CALLS &&
                    recent_rate > epoch_nominee_rate) {
                    PeakMpiEpochHook candidate = peak_mpi_epoch_hook_unlocked(i);
                    if (candidate.listener) {
                        epoch_nominee = candidate;
                        epoch_nominee_rate = recent_rate;
                    }
                }
#endif
                attached_recent_sum += recent_rate;
                attached_lifetime_sum += ratio;
            }
        }
        peak_general_listener_runtime_accounting_snapshot(&detach_accounting);
        control_pause_wall_ns =
            peak_general_listener_control_wall_ns_since_heartbeat(
                &detach_accounting);
        control_spent_seconds = (double)control_pause_wall_ns / 1e9;
#ifdef PEAK_HAVE_FORK_PROFILE
        last_heartbeat_cost = profile_spent_seconds + control_spent_seconds;
#endif
        pthread_mutex_unlock(&lock);
        peak_general_listener_management_cpu_checkpoint(
            &management_cpu_checkpoint_ns,
            &management_cpu_checkpoint_valid);
        spent_ratio =
            (profile_spent_seconds + control_spent_seconds) /
            total_execution_time;
        attached_pressure = MAX(attached_recent_sum, attached_lifetime_sum);
        profile_global_overhead = attached_pressure;
        double projected_attached_recent_sum = attached_recent_sum;
        double projected_attached_lifetime_sum = attached_lifetime_sum;
        double lifetime_target = global_target_ratio;
        double recent_target = global_target_ratio;
#ifdef HAVE_MPI
        if (enable_global_heartbeat) {
            if (blocked >= 0.0) {
                double cost = profile_spent_seconds + control_spent_seconds;
                PeakMpiActiveClockPolicy lifetime = peak_mpi_active_clock_policy(
                    global_target_ratio, total_execution_time, blocked, cost);
                lifetime_target = lifetime.ratio;
                if (previous_active_blocked >= 0.0 &&
                    total_execution_time > previous_active_elapsed &&
                    blocked >= previous_active_blocked && cost >= previous_active_cost) {
                    double recent_elapsed = total_execution_time - previous_active_elapsed;
                    double recent_blocked = blocked - previous_active_blocked;
                    double recent_overlap = cost - previous_active_cost;
                    if (sampler.applied_sleep_seconds <= 0.0) {
                        recent_target = peak_mpi_active_clock_recent_ratio(
                            global_target_ratio, recent_elapsed,
                            fmin(recent_blocked, recent_elapsed), recent_overlap,
                            peak_mpi_active_clock_quantum_seconds(), lifetime_target);
                    }
                    gboolean immediate_pressure =
                        !(attached_recent_sum <= recent_target * peak_global_detach_factor &&
                          attached_lifetime_sum <= lifetime_target * peak_global_detach_factor);
                    if (peak_mpi_active_clock_recent_confirm(
                            &sampled_recent, sampled_recent_horizon, sampled_recent_valid,
                            recent_elapsed, recent_overlap, &sampler, immediate_pressure)) {
                        sampled_recent_windows++;
                        sampled_recent_elapsed = sampled_recent.elapsed;
                        projected_attached_recent_sum =
                            sampled_attached_seconds / sampled_recent_elapsed;
                        recent_target = peak_mpi_active_clock_recent_sampled_ratio(
                            global_target_ratio, &sampled_recent);
                        sampled_recent = (PeakMpiActiveClockRecent){0};
                    }
                } else {
                    sampled_recent = (PeakMpiActiveClockRecent){0};
                }
                previous_active_elapsed = total_execution_time;
                previous_active_blocked = blocked;
                previous_active_cost = cost;
                reported_active_elapsed = total_execution_time;
                reported_active_blocked = blocked;
                last_active_budget = lifetime.budget;
            } else {
                /* Recent hook rates cover just one heartbeat interval. */
                previous_active_blocked = -1.0;
                if (blocked != PEAK_MPI_CLOCK_UNAVAILABLE) {
                    /* A raced snapshot cannot grant fresh lifetime headroom. */
                    lifetime_target = peak_mpi_active_clock_carried_ratio(
                        global_target_ratio, total_execution_time, last_active_budget);
                }
            }
        }
#endif

        /* 1) Per-target detach. */
        if (detach_observation_ready && enable_per_target_heartbeat) {
            pthread_mutex_lock(&lock);
            for (size_t i = 0; i < heartbeat_capacity; i++) {
                if (!(hook_address[i] && array_listener[i])) continue;
                if (!peak_general_listener_hook_is_attached_for_policy_unlocked(
                        i)) {
                    continue;
                }

                if (calls_snapshot[i] >= PEAK_GLOBAL_DETACH_MIN_CALLS &&
                    ratio_snapshot[i] > target_profile_ratio) {
                    gboolean accepted =
                        peak_general_listener_request_detach_with_context_unlocked(
                            i,
                            PEAK_HOOK_REQUEST_SOURCE_PER_TARGET_HEARTBEAT,
                            calls_snapshot[i],
                            lifetime_snapshot[i],
                            profile_global_overhead,
                            total_execution_time,
                            rate_snapshot[i]);
                    if (accepted) {
                        wake_controller = TRUE;
                        double detach_rate = sampled_recent_elapsed > 0.0
                            ? peak_heartbeat_recent_rate(
                                calls_snapshot[i], sampled_recent_baseline[i].calls,
                                sampled_recent_elapsed)
                            : rate_snapshot[i];
                        projected_attached_recent_sum -= detach_rate;
                        if (projected_attached_recent_sum < 0.0) {
                            projected_attached_recent_sum = 0.0;
                        }
                        projected_attached_lifetime_sum -= ratio_snapshot[i];
                        if (projected_attached_lifetime_sum < 0.0) {
                            projected_attached_lifetime_sum = 0.0;
                        }
                    }
                }
            }
             pthread_mutex_unlock(&lock);
        }

        /* 2) Global detach. */
        const gboolean global_pressure =
            projected_attached_recent_sum > recent_target * peak_global_detach_factor ||
            projected_attached_lifetime_sum > lifetime_target * peak_global_detach_factor;
        if (detach_observation_ready && enable_global_heartbeat) {
            if (global_pressure) {
                size_t n_attached = 0;
                pthread_mutex_lock(&lock);
                for (size_t i = 0; i < heartbeat_capacity; i++) {
                    if (!(hook_address[i] && array_listener[i])) continue;
                    if (!peak_general_listener_hook_is_attached_for_policy_unlocked(
                            i)) {
                        continue;
                    }
                    if (calls_snapshot[i] < PEAK_GLOBAL_DETACH_MIN_CALLS) {
                        continue;
                    }
                    double detach_rate = sampled_recent_elapsed > 0.0
                        ? peak_heartbeat_recent_rate(
                            calls_snapshot[i], sampled_recent_baseline[i].calls,
                            sampled_recent_elapsed)
                        : rate_snapshot[i];
                    double contribution = MAX(detach_rate, ratio_snapshot[i]);
                    if (contribution <= 0.0) continue;
                    if (recent_target != lifetime_target)
                        contribution = MAX(detach_rate / MAX(recent_target, 1e-15),
                            ratio_snapshot[i] / MAX(lifetime_target, 1e-15));
                    entries[n_attached].index = i;
                    entries[n_attached].ratio = contribution;
                    entries[n_attached].rate = detach_rate;
                    entries[n_attached].lifetime = ratio_snapshot[i];
                    n_attached++;
                }

                double reduced_recent_sum = projected_attached_recent_sum;
                double reduced_lifetime_sum = projected_attached_lifetime_sum;
                gboolean recent_exceeded = reduced_recent_sum > recent_target;
                gboolean lifetime_exceeded = reduced_lifetime_sum > lifetime_target;
                peak_heartbeat_sort_detach_entries(entries, n_attached,
                                                   recent_exceeded,
                                                   lifetime_exceeded);
                for (size_t k = 0; k < n_attached; k++) {
                    size_t idx = entries[k].index;

                    if ((!recent_exceeded || entries[k].rate <= 0.0) &&
                        (!lifetime_exceeded || entries[k].lifetime <= 0.0)) {
                        break;
                    }

                    if (!(hook_address[idx] && array_listener[idx])) continue;
                    if (!peak_general_listener_hook_is_attached_for_policy_unlocked(
                            idx)) {
                        continue;
                    }
                    gboolean accepted =
                        peak_general_listener_request_detach_with_context_unlocked(
                            idx,
                            PEAK_HOOK_REQUEST_SOURCE_GLOBAL_HEARTBEAT,
                            calls_snapshot[idx],
                            lifetime_snapshot[idx],
                            profile_global_overhead,
                            total_execution_time,
                            rate_snapshot[idx]);
                    if (accepted) {
                        wake_controller = TRUE;
                        reduced_recent_sum -= entries[k].rate;
                        if (reduced_recent_sum < 0.0) {
                            reduced_recent_sum = 0.0;
                        }
                        reduced_lifetime_sum -= entries[k].lifetime;
                        if (reduced_lifetime_sum < 0.0) {
                            reduced_lifetime_sum = 0.0;
                        }
                        gboolean both_exceeded = recent_exceeded && lifetime_exceeded;
                        recent_exceeded = reduced_recent_sum > recent_target;
                        lifetime_exceeded = reduced_lifetime_sum > lifetime_target;
                        /* Detach only lowers pressure, so the remaining
                         * candidates need at most one change in ordering. */
                        if (both_exceeded && recent_exceeded != lifetime_exceeded) {
                            peak_heartbeat_sort_detach_entries(
                                entries + k + 1, n_attached - k - 1,
                                recent_exceeded, lifetime_exceeded);
                        }
                    }
                }
                projected_attached_recent_sum = reduced_recent_sum;
                projected_attached_lifetime_sum = reduced_lifetime_sum;
                pthread_mutex_unlock(&lock);
            }
        }

#ifdef HAVE_MPI
        /* MPI synchronization epoch detach. */
        /* Admit only the nominated hook after ordinary policy. */
        if (enable_global_heartbeat &&
            (epoch_nominee.listener || have_mpi_epoch_nomination)) {
            pthread_mutex_lock(&lock);
            bool allow_epoch = detach_observation_ready && blocked >= 0.0 &&
                sampled_recent_elapsed == 0.0 && !global_pressure && !wake_controller &&
                atomic_load_explicit(&heartbeat_running, memory_order_acquire) &&
                !peak_general_controller_mpi_finalize_requested();
            if (!allow_epoch || now > mpi_epoch.expires ||
                (mpi_epoch.confirmed_at > 0.0 ? mpi_epoch.confirmed_at <= now :
                 atomic_load_explicit(&peak_mpi_epoch_armed, memory_order_relaxed) == 0)) {
                epoch_intervals += mpi_epoch.completed_intervals;
                epoch_groups += mpi_epoch.confirmed_at > 0.0;
                atomic_store_explicit(&peak_mpi_epoch_armed, 0, memory_order_relaxed);
                size_t hook = mpi_epoch.nominee.hook;
                if (allow_epoch && hook < heartbeat_capacity &&
                    calls_snapshot[hook] >= PEAK_GLOBAL_DETACH_MIN_CALLS &&
                    peak_mpi_epoch_ready(&mpi_epoch, peak_mpi_epoch_hook_unlocked(hook), now) &&
                    !peak_general_controller_has_pending_unlocked() &&
                    peak_second() <= mpi_epoch.expires &&
                    peak_general_listener_request_detach_with_context_unlocked(
                        hook, PEAK_HOOK_REQUEST_SOURCE_GLOBAL_HEARTBEAT, calls_snapshot[hook],
                        lifetime_snapshot[hook], profile_global_overhead,
                        total_execution_time, rate_snapshot[hook])) {
                    ++epoch_requests;
                    wake_controller = TRUE;
                    projected_attached_recent_sum =
                        fmax(0.0, projected_attached_recent_sum - rate_snapshot[hook]);
                    projected_attached_lifetime_sum =
                        fmax(0.0, projected_attached_lifetime_sum - ratio_snapshot[hook]);
                }
                mpi_epoch = (PeakMpiEpoch){0};
                have_mpi_epoch_nomination = false;
            }
            if (allow_epoch && !wake_controller && epoch_nominee.listener &&
                mpi_epoch.confirmed_at == 0.0 &&
                atomic_load_explicit(&peak_mpi_epoch_armed, memory_order_relaxed) == 0) {
                PeakMpiEpochHook hook = peak_mpi_epoch_hook_unlocked(epoch_nominee.hook);
                double min_rate = peak_mpi_epoch_cost_fraction(global_target_ratio) /
                                  peak_general_overhead;
                if (peak_mpi_epoch_same_hook(epoch_nominee, hook) &&
                    peak_general_listener_positive_finite(min_rate)) {
                    mpi_epoch = (PeakMpiEpoch){
                        .nominee = hook,
                        .nominated_at = now,
                        .expires = now + heartbeat_observation_horizon_seconds,
                        .min_calls_per_second = min_rate
                    };
                    have_mpi_epoch_nomination = true;
                    if (++mpi_epoch_nomination == 0)
                        ++mpi_epoch_nomination;
                    atomic_store_explicit(&peak_mpi_epoch_armed, mpi_epoch_nomination,
                                          memory_order_relaxed);
                }
            }
            pthread_mutex_unlock(&lock);
        }
#endif

        /* 3) Reattach. */
        if (detach_observation_ready &&
            enable_reattach &&
            (scheduled_reattach_check || short_reattach_retry_ready)) {
            last_reattach_check = now;
#ifdef PEAK_HAVE_FORK_PROFILE
            /* Reserve inherited overspend only when admitting more work.
             * A parent's cost alone must never send a cold child target
             * through an entire detach cooldown. This snapshot is local
             * to this heartbeat, so the debit is never accumulated twice. */
            profile_spent_seconds += fork_budget_debit;
#endif
            double reattach_gate_ratio = 0.0;
            double reattach_spent_seconds = 0.0;
            double reattach_risk_spent_ratio = 0.0;
            double headroom_seconds = 0.0;
            double active_headroom_seconds = 0.0;
            gboolean bound_active_headroom = lifetime_target < global_target_ratio;
            PeakDetachAccountingSnapshot reattach_accounting_before;
            PeakDetachAccountingSnapshot reattach_accounting_after;
            gboolean reattach_accounting_before_valid =
                peak_general_listener_runtime_accounting_snapshot(
                    &reattach_accounting_before);
            double last_stop_seconds =
                peak_detach_controller_last_stop_window_us() / 1e6;
            double predicted_batch_stop_seconds = DBL_MAX;
            gboolean reattach_accounting_after_valid =
                peak_general_listener_runtime_accounting_snapshot(
                    &reattach_accounting_after);
            gboolean reattach_accounting_coherent =
                reattach_accounting_before_valid &&
                reattach_accounting_after_valid &&
                reattach_accounting_before.completed_stop_window_count <
                    (UINT64_MAX - 1) &&
                reattach_accounting_before.failed_stop_window_count <
                    (UINT64_MAX - 1) &&
                reattach_accounting_before.stop_window_wall_ns <
                    (UINT64_MAX - 1) &&
                reattach_accounting_after.completed_stop_window_count <
                    (UINT64_MAX - 1) &&
                reattach_accounting_after.failed_stop_window_count <
                    (UINT64_MAX - 1) &&
                reattach_accounting_after.stop_window_wall_ns <
                    (UINT64_MAX - 1) &&
                reattach_accounting_before.completed_stop_window_count ==
                    reattach_accounting_after.completed_stop_window_count &&
                reattach_accounting_before.failed_stop_window_count ==
                    reattach_accounting_after.failed_stop_window_count &&
                reattach_accounting_before.stop_window_wall_ns ==
                    reattach_accounting_after.stop_window_wall_ns;
            double reattach_control_spent_seconds =
                (double)peak_general_listener_control_wall_ns_since_heartbeat(
                    &reattach_accounting_after) / 1e9;
            double reattach_control_risk_seconds = DBL_MAX;
            gboolean reattach_budget_ok =
                reattach_accounting_coherent &&
                (enable_per_target_heartbeat || enable_global_heartbeat) &&
                peak_general_listener_positive_finite(total_execution_time) &&
                peak_general_listener_nonnegative_finite(global_target_ratio) &&
                peak_general_listener_nonnegative_finite(
                    peak_global_reattach_factor) &&
                peak_general_listener_nonnegative_finite(
                    profile_spent_seconds) &&
                peak_general_listener_nonnegative_finite(
                    reattach_control_spent_seconds) &&
                peak_general_listener_nonnegative_finite(
                    last_stop_seconds) &&
                peak_general_listener_multiply_nonnegative_finite(
                    reattach_control_spent_seconds,
                    (double)local_mpi_ranks,
                    &reattach_control_risk_seconds) &&
                peak_general_listener_multiply_nonnegative_finite(
                    last_stop_seconds,
                    (double)local_mpi_ranks,
                    &predicted_batch_stop_seconds) &&
                peak_general_listener_add_nonnegative_finite(
                    profile_spent_seconds,
                    reattach_control_risk_seconds,
                    &reattach_spent_seconds) &&
                peak_general_listener_multiply_nonnegative_finite(
                    peak_global_reattach_factor,
                    global_target_ratio,
                    &reattach_gate_ratio) &&
                peak_general_listener_multiply_nonnegative_finite(
                    global_target_ratio,
                    total_execution_time,
                    &headroom_seconds) &&
                peak_general_listener_subtract_nonnegative_finite(
                    &headroom_seconds,
                    profile_spent_seconds) &&
                peak_general_listener_subtract_nonnegative_finite(
                    &headroom_seconds,
                    reattach_control_risk_seconds);
            if (reattach_budget_ok) {
                reattach_risk_spent_ratio =
                    reattach_spent_seconds / total_execution_time;
                reattach_budget_ok =
                    peak_general_listener_nonnegative_finite(
                        reattach_risk_spent_ratio) &&
                    reattach_risk_spent_ratio <= reattach_gate_ratio;
            }

            /* The wall-clock gate retains the original local-rank STOP
             * risk. The active clock separately limits this rank's raw spend. */
            if (reattach_budget_ok && bound_active_headroom) {
                reattach_budget_ok =
                    peak_general_listener_multiply_nonnegative_finite(
                        lifetime_target, total_execution_time,
                        &active_headroom_seconds) &&
                    peak_mpi_active_clock_reattach_debit(
                        &active_headroom_seconds, profile_spent_seconds,
                        reattach_control_spent_seconds, 1);
            }

            if (reattach_budget_ok) {
                size_t pending_mutation_count = 0;
                size_t detached_cnt = 0;
                size_t admitted_count = 0;

                projected_pending_reattach_seconds = 0.0;
                pthread_mutex_lock(&lock);
                for (size_t i = 0; i < heartbeat_capacity; i++) {
                    double projected_seconds;
                    double projected_ratio;
                    gboolean per_target_eligible;
                    gboolean global_eligible;

                    if (!(hook_address[i] && array_listener[i])) continue;
                    if (peak_hook_states == NULL) continue;
                    if (peak_hook_states[i] == PEAK_HOOK_DETACH_REQUESTED ||
                        peak_hook_states[i] == PEAK_HOOK_DETACHING ||
                        peak_hook_states[i] == PEAK_HOOK_REATTACH_REQUESTED ||
                        peak_hook_states[i] == PEAK_HOOK_REATTACHING) {
                        pending_mutation_count++;
                    }
                    if (peak_hook_states[i] == PEAK_HOOK_REATTACH_REQUESTED ||
                        peak_hook_states[i] == PEAK_HOOK_REATTACHING) {
                        double projected_seconds =
                            peak_general_listener_projected_detach_profile_seconds_unlocked(
                                i,
                                profile_seconds_snapshot[i]);
                        double historical_rate =
                            peak_general_listener_historical_profile_rate(
                                projected_seconds,
                                total_execution_time);
                        double pending_rate = historical_rate;
                        if (peak_hook_pending_request_rate != NULL &&
                            peak_general_listener_positive_finite(
                                peak_hook_pending_request_rate[i])) {
                            pending_rate = peak_hook_pending_request_rate[i];
                        }
                        double pending_lease_seconds =
                            peak_general_listener_next_observation_lease_seconds(
                                pending_rate,
                                heartbeat_observation_horizon_seconds);
                        if (pending_lease_seconds == DBL_MAX ||
                            !peak_general_listener_add_nonnegative_finite(
                                projected_pending_reattach_seconds,
                                pending_lease_seconds,
                                &projected_pending_reattach_seconds)) {
                            reattach_budget_ok = FALSE;
                        }
                    }
                    if (!peak_detached[i]) continue;
                    if (peak_need_detach[i]) continue;
                    if (peak_hook_states[i] != PEAK_HOOK_DETACHED) {
                        continue;
                    }
                    if (!peak_general_listener_reattach_cooldown_ready_unlocked(
                            i,
                            now)) {
                        continue;
                    }

                    projected_seconds =
                        peak_general_listener_projected_detach_profile_seconds_unlocked(
                            i,
                            profile_seconds_snapshot[i]);
                    projected_ratio =
                        projected_seconds / total_execution_time;
                    per_target_eligible =
                        enable_per_target_heartbeat &&
                        projected_ratio <= target_profile_ratio;
                    global_eligible = enable_global_heartbeat;
                    if (!per_target_eligible && !global_eligible) {
                        continue;
                    }

                    entries[detached_cnt].index = i;
                    entries[detached_cnt].ratio = projected_seconds;
                    entries[detached_cnt].rate =
                        peak_hook_last_detach_time != NULL
                            ? peak_hook_last_detach_time[i]
                            : 0.0;
                    entries[detached_cnt].lifetime = projected_ratio;
                    detached_cnt++;
                }

                size_t pending_batch_windows =
                    (pending_mutation_count +
                     PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES - 1) /
                    PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES;
                double pending_stop_seconds = 0.0;
                reattach_budget_ok =
                    reattach_budget_ok &&
                    projected_pending_reattach_seconds != DBL_MAX &&
                    peak_general_listener_subtract_nonnegative_finite(
                        &headroom_seconds,
                        projected_pending_reattach_seconds) &&
                    peak_general_listener_multiply_nonnegative_finite(
                        (double)pending_batch_windows,
                        predicted_batch_stop_seconds,
                        &pending_stop_seconds) &&
                    peak_general_listener_subtract_nonnegative_finite(
                        &headroom_seconds,
                        pending_stop_seconds) &&
                    headroom_seconds > 0.0;
                if (reattach_budget_ok && bound_active_headroom) {
                    reattach_budget_ok = peak_mpi_active_clock_reattach_debit(
                        &active_headroom_seconds, projected_pending_reattach_seconds,
                        last_stop_seconds, pending_batch_windows);
                }

                if (reattach_budget_ok && detached_cnt > 1) {
                    qsort(entries,
                          detached_cnt,
                          sizeof(OverheadEntry),
                          compare_rate_inc);
                }

                for (size_t k = 0;
                     reattach_budget_ok && headroom_seconds > 0.0 &&
                         k < detached_cnt;
                     k++) {
                    size_t i = entries[k].index;
                    double projected_seconds;
                    double projected_ratio;
                    double request_rate;
                    double incremental_lease_seconds;
                    gboolean per_target_eligible;
                    gboolean global_eligible;
                    PeakHookRequestSource source;
                    gboolean still_detached =
                        hook_address[i] && array_listener[i] &&
                        peak_detached[i] && !peak_need_detach[i] &&
                        peak_hook_states != NULL &&
                        peak_hook_states[i] == PEAK_HOOK_DETACHED;
                    if (!still_detached) continue;
                    if (!peak_general_listener_reattach_cooldown_ready_unlocked(
                            i,
                            now)) {
                        continue;
                    }

                    projected_seconds = entries[k].ratio;
                    projected_ratio = entries[k].lifetime;
                    per_target_eligible =
                        enable_per_target_heartbeat &&
                        projected_ratio <= target_profile_ratio;
                    global_eligible = enable_global_heartbeat;
                    if (!per_target_eligible && !global_eligible) {
                        continue;
                    }
                    source = per_target_eligible
                                 ? PEAK_HOOK_REQUEST_SOURCE_PER_TARGET_HEARTBEAT
                                 : PEAK_HOOK_REQUEST_SOURCE_GLOBAL_HEARTBEAT;
                    request_rate =
                        peak_general_listener_historical_profile_rate(
                            projected_seconds,
                            total_execution_time);
                    incremental_lease_seconds =
                        peak_general_listener_next_observation_lease_seconds(
                            request_rate,
                            heartbeat_observation_horizon_seconds);

                    size_t before_count =
                        pending_mutation_count + admitted_count;
                    size_t after_count = before_count + 1;
                    size_t before_windows =
                        (before_count +
                         PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES - 1) /
                        PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES;
                    size_t after_windows =
                        (after_count +
                         PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES - 1) /
                        PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES;
                    double extra_stop_seconds = DBL_MAX;
                    (void)peak_general_listener_multiply_nonnegative_finite(
                        (double)(after_windows - before_windows),
                        predicted_batch_stop_seconds,
                        &extra_stop_seconds);
                    double candidate_seconds = DBL_MAX;
                    double remaining_headroom_seconds = headroom_seconds;
                    if (incremental_lease_seconds != DBL_MAX) {
                        (void)peak_general_listener_add_nonnegative_finite(
                            incremental_lease_seconds,
                            extra_stop_seconds,
                            &candidate_seconds);
                    }

                    if (candidate_seconds == DBL_MAX ||
                        !peak_general_listener_subtract_nonnegative_finite(
                            &remaining_headroom_seconds,
                            candidate_seconds)) {
                        continue;
                    }

                    double remaining_active_headroom = active_headroom_seconds;
                    if (bound_active_headroom &&
                        !peak_mpi_active_clock_reattach_debit(
                            &remaining_active_headroom, incremental_lease_seconds,
                            last_stop_seconds, after_windows - before_windows)) {
                        continue;
                    }

                    gboolean accepted;
                    double request_ratio =
                        projected_seconds / total_execution_time;
                    accepted =
                        peak_general_listener_request_reattach_with_context_unlocked(
                            i,
                            source,
                            calls_snapshot[i],
                            request_ratio,
                            spent_ratio,
                            total_execution_time,
                            request_rate);
                    if (!accepted) {
                        continue;
                    }

                    wake_controller = TRUE;
                    headroom_seconds = remaining_headroom_seconds;
                    active_headroom_seconds = remaining_active_headroom;
                    admitted_count++;
                }
                pthread_mutex_unlock(&lock);
            }
        }

        if (wake_controller) {
            peak_general_listener_controller_wake();
        }

        /* Adapt the next heartbeat sleep interval. */
        double gdt = now - prev_global_time;
        if (gdt <= 1e-12) gdt = 1e-12;

        double global_rate =
            (profile_global_overhead - prev_global_overhead) / gdt;
        ema_global_rate = hb_ema_a * global_rate + (1.0 - hb_ema_a) * ema_global_rate;

        prev_global_overhead = profile_global_overhead;
        prev_global_time     = now;

        /* Normalized amount by which overhead exceeds the global target. */
        double err = (lifetime_target > 0.0)
                         ? (profile_global_overhead / lifetime_target - 1.0)
                         : 0.0;
        if (err < 0.0) err = 0.0;

        const double error_denominator = 1.0 + hb_k_err * err;
        double denominator = error_denominator + hb_k_rate * ema_global_rate;
#ifdef HAVE_MPI
        /* A falling or unordered rate cannot cancel the active-clock budget error. */
        if (reported_active_elapsed > 0.0 && blocked != PEAK_MPI_CLOCK_UNAVAILABLE)
            denominator = fmax(fmax(1.0, error_denominator), denominator);
#endif
        double scale = 1.0 / denominator;

        long long sleep_us = (long long)(clipd((double)heartbeat_time * scale,
                                       (double)hb_min_us,
                                       (double)hb_max_us) + 0.5);

        peak_general_listener_management_cpu_checkpoint(
            &management_cpu_checkpoint_ns,
            &management_cpu_checkpoint_valid);
        if (!peak_heartbeat_wait_us((unsigned int)sleep_us, active_sampler)) {
            break;
        }
    }

cleanup:
#ifdef HAVE_MPI
    if (reported_active_elapsed > 0.0) {
        peak_log_debug("[peak mpi active clock] pid=%ld elapsed=%.9g blocked=%.9g "
                       "lifetime_target=%.9g configured_target=%.9g "
                       "phase_probes=%llu phase_windows=%llu phase_corrections=%llu "
                       "phase_seconds=%.9g\n",
                       (long)getpid(), reported_active_elapsed, reported_active_blocked,
                       peak_mpi_active_clock_carried_ratio(
                           global_target_ratio, reported_active_elapsed, last_active_budget),
                       (double)global_target_ratio,
                       (unsigned long long)sampler.attempted_probes,
                       (unsigned long long)sampler.sampled_windows,
                       (unsigned long long)sampler.corrected_windows,
                       sampler.sampled_seconds);
    }
    if (sampler.sampled_windows) {
        peak_log_debug("[peak mpi active clock phase] pid=%ld sampled_residence=%.9g "
                       "sampled_raw=%.9g occupancy_seconds=%.9g recent_sampled_windows=%llu\n",
                       (long)getpid(), sampler.sampled_residence, sampler.sampled_raw,
                       sampler.occupancy_seconds, (unsigned long long)sampled_recent_windows);
    }
#endif
    pthread_mutex_lock(&lock);
#ifdef HAVE_MPI
    atomic_store_explicit(&peak_mpi_epoch_armed, 0, memory_order_relaxed);
    epoch_intervals += mpi_epoch.completed_intervals;
    epoch_groups += mpi_epoch.confirmed_at > 0.0;
    mpi_epoch = (PeakMpiEpoch){0};
#endif
    peak_general_listener_snapshot_heartbeat_overhead_seconds_unlocked();
    pthread_mutex_unlock(&lock);
#ifdef HAVE_MPI
    if (reported_active_elapsed > 0.0) {
        peak_log_debug("[peak mpi sync epochs] pid=%ld intervals=%llu groups=%llu requests=%llu\n",
                       (long)getpid(), (unsigned long long)epoch_intervals,
                       (unsigned long long)epoch_groups, (unsigned long long)epoch_requests);
    }
#endif
    g_free(previous_time);
    g_free(previous_calls);
    g_free(recent_baseline_ready);
    g_free(sampled_recent_baseline);
    g_free(rate_snapshot);
    g_free(ratio_snapshot);
    g_free(lifetime_snapshot);
    g_free(profile_seconds_snapshot);
    g_free(calls_snapshot);
    g_free(entries);

    gum_interceptor_unignore_current_thread(interceptor);
    peak_general_listener_fast_unignore_current_thread();
    return NULL;
}

/* Invocation callbacks. */
void
peak_general_listener_suspend_callbacks(void)
{
    atomic_store_explicit(&peak_general_callbacks_suspended,
                          TRUE,
                          memory_order_release);
}

void
peak_general_listener_note_mpi_finalize_requested(void)
{
    atomic_store_explicit(&peak_general_mpi_finalize_requested,
                          TRUE,
                          memory_order_release);
}

#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_checkpoint_test_mutation_contender_invalidated;
#endif

static void
peak_general_listener_checkpoint_shadow_update(
    PeakGeneralListenerCheckpointShadow* shadow,
    gdouble duration,
    gdouble exclusive_duration)
{
    if (atomic_load_explicit(&shadow->invalid, memory_order_relaxed)) {
        return;
    }
    gulong observed = atomic_load_explicit(&shadow->sequence,
                                           memory_order_acquire);

    for (unsigned int attempt = 0; attempt < 2; attempt++) {
        if (atomic_load_explicit(&shadow->invalid, memory_order_relaxed)) {
            return;
        }
        if ((observed & 1UL) != 0) {
            break;
        }
        if (atomic_compare_exchange_strong_explicit(&shadow->sequence,
                                                    &observed,
                                                    observed + 1UL,
                                                    memory_order_acquire,
                                                    memory_order_relaxed)) {
            shadow->completed_calls++;
            shadow->total_time += duration;
            shadow->exclusive_time += exclusive_duration;
            if (shadow->completed_calls == 1) {
                shadow->max_time = (gfloat)duration;
                shadow->min_time = (gfloat)duration;
            } else {
                if (duration > shadow->max_time) {
                    shadow->max_time = (gfloat)duration;
                }
                if (duration < shadow->min_time) {
                    shadow->min_time = (gfloat)duration;
                }
            }
            atomic_store_explicit(&shadow->sequence,
                                  observed + 2UL,
                                  memory_order_release);
            return;
        }
        if ((observed & 1UL) != 0) {
            break;
        }
    }
    int expected_invalid = 0;
    if (!atomic_compare_exchange_strong_explicit(&shadow->invalid,
                                                 &expected_invalid,
                                                 1,
                                                 memory_order_release,
                                                 memory_order_relaxed)) {
        return;
    }
#ifdef PEAK_ENABLE_TEST_HOOKS
    atomic_store_explicit(&peak_checkpoint_test_mutation_contender_invalidated,
                          1,
                          memory_order_release);
#endif
}

#ifdef PEAK_ENABLE_TEST_HOOKS
static PeakGeneralListener* peak_checkpoint_test_mutation_listener;
static size_t peak_checkpoint_test_mutation_index;
static gulong peak_checkpoint_test_mutation_sequence;

PEAK_API int
peak_general_listener_test_checkpoint_mutation_begin(void)
{
    PeakGeneralListener* listener;
    PeakGeneralListenerCheckpointShadow* shadow;

    if (array_listener == NULL || peak_hook_address_count == 0 ||
        array_listener[0] == NULL || peak_max_num_threads == 0 ||
        peak_checkpoint_test_mutation_listener != NULL) {
        return EINVAL;
    }
    listener = PEAKGENERAL_LISTENER(array_listener[0]);
    for (size_t index = 0;
         index < listener->fast_stats_capacity;
         index++) {
        if (peak_general_listener_num_calls_load(
                peak_general_listener_num_calls_slot(listener, index)) != 0) {
            peak_checkpoint_test_mutation_index = index;
            break;
        }
    }
    if (peak_general_listener_num_calls_load(
            peak_general_listener_num_calls_slot(
                listener,
                peak_checkpoint_test_mutation_index)) == 0) {
        return EINVAL;
    }
    if (listener->checkpoint_shadow == NULL) {
        return EINVAL;
    }
    for (size_t index = 0;
         index < listener->fast_stats_capacity;
         index++) {
        PeakGeneralListenerCheckpointShadow* current =
            &listener->checkpoint_shadow[index];

        atomic_store_explicit(&current->sequence, 0, memory_order_relaxed);
        atomic_store_explicit(&current->invalid, 0, memory_order_relaxed);
        current->completed_calls = 0;
        current->total_time = 0.0;
        current->exclusive_time = 0.0;
        current->max_time = 0.0f;
        current->min_time = 0.0f;
    }
    shadow = &listener->checkpoint_shadow[peak_checkpoint_test_mutation_index];
    peak_checkpoint_test_mutation_sequence = 0;
    if (!atomic_compare_exchange_strong_explicit(&shadow->sequence,
                                                 &peak_checkpoint_test_mutation_sequence,
                                                 1,
                                                 memory_order_acquire,
                                                 memory_order_relaxed)) {
        return EAGAIN;
    }
    shadow->total_time = 170.0;
    shadow->exclusive_time = 85.0;
    shadow->max_time = 10.0f;
    shadow->min_time = 10.0f;
    shadow->completed_calls = 1;
    peak_checkpoint_test_mutation_listener = listener;
    atomic_store_explicit(&peak_checkpoint_test_mutation_contender_invalidated,
                          0,
                          memory_order_release);
    return 0;
}

PEAK_API void
peak_general_listener_test_checkpoint_mutation_release(void)
{
    if (peak_checkpoint_test_mutation_listener != NULL) {
        atomic_store_explicit(
            &peak_checkpoint_test_mutation_listener->checkpoint_shadow[
                peak_checkpoint_test_mutation_index].sequence,
            peak_checkpoint_test_mutation_sequence + 2UL,
            memory_order_release);
        peak_checkpoint_test_mutation_listener = NULL;
    }
}

PEAK_API int
peak_general_listener_test_checkpoint_mutation_contend(void)
{
    PeakGeneralListener* listener = peak_checkpoint_test_mutation_listener;
    size_t index = peak_checkpoint_test_mutation_index;
    if (listener == NULL) {
        return EINVAL;
    }
    peak_general_listener_checkpoint_shadow_update(
        &listener->checkpoint_shadow[index], 20.0, 10.0);
    return 0;
}

PEAK_API int
peak_general_listener_test_checkpoint_mutation_contender_invalidated(void)
{
    return atomic_load_explicit(&peak_checkpoint_test_mutation_contender_invalidated,
                                memory_order_acquire);
}
#endif

static void
peak_general_listener_abandon_current_invocation(PeakInvocationData* priv,
                                                 gboolean use_pause_guard)
{
    (void)use_pause_guard;

    if (priv == NULL || !priv->initialized) {
        return;
    }

    if (peak_general_listener_pop_invocation(priv, NULL) &&
        thread_data.level > 0) {
        thread_data.entries[thread_data.level].child_time = 0.0;
    }
}

static gboolean
peak_general_listener_pop_invocation(PeakInvocationData* priv,
                                     gdouble* child_duration_out)
{
    if (child_duration_out != NULL) {
        *child_duration_out = 0.0;
    }

    if (priv == NULL || !priv->initialized ||
        thread_data.entries == NULL ||
        thread_data.level == 0 ||
        priv->stack_level == 0 ||
        thread_data.level < priv->stack_level) {
        if (priv != NULL) {
            priv->initialized = FALSE;
            priv->stack_level = 0;
        }
        return FALSE;
    }

    while (thread_data.level > priv->stack_level) {
        thread_data.level--;
        peak_general_listener_abandon_entry(
            &thread_data,
            &thread_data.entries[thread_data.level]);
    }

    thread_data.level--;
    if (child_duration_out != NULL) {
        *child_duration_out =
            thread_data.entries[thread_data.level].child_time;
    }
    peak_general_listener_abandon_entry(
        &thread_data,
        &thread_data.entries[thread_data.level]);
    priv->initialized = FALSE;
    priv->stack_level = 0;
    return TRUE;
}

static gdouble
peak_general_listener_exclusive_duration(gdouble total_duration,
                                         gdouble child_duration)
{
    if (child_duration >= total_duration) {
        return 0.0;
    }

    return total_duration - child_duration;
}

static inline guint64
peak_general_listener_monotonic_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (guint64)now.tv_sec * G_GUINT64_CONSTANT(1000000000) +
           (guint64)now.tv_nsec;
}

static inline __attribute__((always_inline)) gboolean
peak_general_listener_try_publish_detach_count_request(
    PeakGeneralListener* listener,
    gulong current_num_calls)
{
    if (G_LIKELY(current_num_calls != peak_detach_count)) {
        return FALSE;
    }

    /*
     * State, request, and lifecycle generation share one atomic word.  A
     * callback delayed across any state transition retains an old generation,
     * so its single snapshot CAS fails even if the hook is ATTACHED again.
     * A threshold crossing observed while the mirror is non-ATTACHED is
     * intentionally scoped to that already-active lifecycle and is not
     * replayed after reattach.  Startup/JIT/dlopen activation is different:
     * no prior lifecycle exists, so an UNRESOLVED crossing is carried by the
     * packed initial-crossing bit into the first ATTACHED generation.
     */
    unsigned long long control =
        atomic_load_explicit(&listener->callback_hook_control,
                             memory_order_acquire);
    if (peak_general_listener_callback_hook_state(control) ==
        PEAK_HOOK_ATTACHED) {
        return peak_general_listener_try_publish_detach_count_request_snapshot(
            listener,
            control);
    }
    if (peak_general_listener_callback_hook_state(control) !=
        PEAK_HOOK_UNRESOLVED) {
        return FALSE;
    }
    unsigned long long unresolved_control = control;

    /*
     * Before the first canonical ATTACHED publication, record the crossing in
     * the same CAS domain.  If the state writer won the race, the failed CAS
     * updates control; retry exactly once only when that new generation is
     * ATTACHED.  Never retry across a detach/reattach lifecycle.
     */
    if (peak_general_listener_try_publish_initial_detach_count_crossing_snapshot(
            listener,
            &control)) {
        return FALSE;
    }
    if (!peak_general_listener_first_attached_generation_is_adjacent(
            unresolved_control,
            control)) {
        return FALSE;
    }
    return peak_general_listener_try_publish_detach_count_request_snapshot(
        listener,
        control);
}

static void
peak_general_listener_on_enter(GumInvocationListener* listener,
                               GumInvocationContext* ic)
{
    if (!listener) {
        return;
    }
    PeakInvocationData* priv =
        GUM_IC_GET_INVOCATION_DATA(ic, PeakInvocationData);
    priv->initialized = FALSE;
    priv->stack_level = 0;
    if (G_UNLIKELY(thread_data.in_callback)) {
        return;
    }
    if (G_UNLIKELY(pthread_listener_current_thread_excluded())
#ifdef PEAK_ATTACH_RUNTIME
        && listener != peak_calibration_listener
#endif
        ) {
        return;
    }
    thread_data.in_callback = TRUE;
    if (atomic_load_explicit(&peak_general_callbacks_suspended,
                             memory_order_acquire)) {
        thread_data.in_callback = FALSE;
        return;
    }

    PeakGeneralListener* self = PEAKGENERAL_LISTENER(listener);
    peak_general_listener_thread_state_initialize();
    if (G_UNLIKELY(!thread_data.self_mapped_valid)) {
        peak_general_listener_note_dropped_current_thread();
        thread_data.in_callback = FALSE;
        return;
    }

    size_t index = thread_data.self_mapped_id;
    PeakGeneralInvocationEntry* entry =
        peak_general_listener_push_invocation(priv);
    priv->stack_level = thread_data.level;
    entry->listener = self;
    entry->function_context = ic->function;
    entry->stack_address =
        peak_general_listener_invocation_stack_address(ic);
    entry->gum_stack_depth = gum_invocation_context_get_depth(ic);
    gulong current_num_calls = peak_general_listener_num_calls_increment(
        self, peak_general_listener_num_calls_slot(self, index));
#ifdef PEAK_ATTACH_RUNTIME
    if ((GumInvocationListener*)self == peak_calibration_listener)
        peak_calibration_callbacks++;
#endif

    if (G_UNLIKELY(peak_general_listener_try_publish_detach_count_request(
            self,
            current_num_calls))) {
        peak_general_listener_controller_wake();
    }

    priv->start_time = peak_second();
    priv->initialized = TRUE;
    thread_data.in_callback = FALSE;
}

/* The slot owner is the only callback writer. Relaxed loads and stores
 * allow report readers without imposing an atomic read-modify-write. */
static inline __attribute__((always_inline)) void
peak_general_listener_record_timing(PeakGeneralListener* listener,
                                   size_t index,
                                   gdouble duration,
                                   gdouble exclusive_duration)
{
    _Atomic double* total_time =
        peak_general_listener_total_time_slot(listener, index);
    _Atomic double* exclusive_time =
        peak_general_listener_exclusive_time_slot(listener, index);
    _Atomic float* max_time =
        peak_general_listener_max_time_slot(listener, index);
    _Atomic float* min_time =
        peak_general_listener_min_time_slot(listener, index);

    _Atomic gulong* timed_calls =
        peak_general_listener_timed_calls_slot(listener, index);
    gulong completed = atomic_load_explicit(timed_calls, memory_order_relaxed);

    atomic_store_explicit(
        total_time,
        atomic_load_explicit(total_time, memory_order_relaxed) + duration,
        memory_order_relaxed);
    if (duration > atomic_load_explicit(max_time, memory_order_relaxed)) {
        atomic_store_explicit(max_time, duration, memory_order_relaxed);
    }
    if (duration < atomic_load_explicit(min_time, memory_order_relaxed) ||
        completed == 0) {
        atomic_store_explicit(min_time, duration, memory_order_relaxed);
    }
    atomic_store_explicit(
        exclusive_time,
        atomic_load_explicit(exclusive_time, memory_order_relaxed) +
            exclusive_duration,
        memory_order_relaxed);
    /* Publish completed timings before a concurrent report reads the slot. */
    atomic_store_explicit(timed_calls, completed + 1, memory_order_release);
}

static void
peak_general_listener_on_leave(GumInvocationListener* listener,
                               GumInvocationContext* ic)
{
    PeakInvocationData* priv =
        GUM_IC_GET_INVOCATION_DATA(ic, PeakInvocationData);
    if (!priv->initialized || G_UNLIKELY(thread_data.in_callback)) {
        return;
    }
    thread_data.in_callback = TRUE;
#ifdef PEAK_HAVE_FORK_PROFILE
    if (G_UNLIKELY(priv->start_time < fork_start_time)) {
        peak_general_listener_abandon_current_invocation(priv, FALSE);
        thread_data.in_callback = FALSE;
        return;
    }
#endif
    if (!listener) {
        if (thread_data.initialized && thread_data.level > 0) {
            thread_data.level--;
            peak_general_listener_abandon_entry(
                &thread_data,
                &thread_data.entries[thread_data.level]);
        }
        priv->initialized = FALSE;
        priv->stack_level = 0;
        thread_data.in_callback = FALSE;
        return;
    }

    if (atomic_load_explicit(&peak_general_callbacks_suspended,
                             memory_order_acquire)) {
        peak_general_listener_abandon_current_invocation(priv, FALSE);
        thread_data.in_callback = FALSE;
        return;
    }

    double end_time = peak_second();
    PeakGeneralListener* self = PEAKGENERAL_LISTENER(listener);
    size_t index = thread_data.self_mapped_id;
    gdouble child_duration = 0.0;
    end_time -= priv->start_time;
    if (!peak_general_listener_pop_invocation(priv, &child_duration)) {
        thread_data.in_callback = FALSE;
        return;
    }
    gdouble exclusive_duration =
        peak_general_listener_exclusive_duration(end_time, child_duration);
    peak_general_listener_record_timing(self, index, end_time, exclusive_duration);
    if (thread_data.level > 0) {
        thread_data.entries[thread_data.level - 1].child_time += end_time;
    }
    if (G_UNLIKELY(self->checkpoint_shadow != NULL)) {
        peak_general_listener_checkpoint_shadow_update(
            &self->checkpoint_shadow[index],
            end_time,
            exclusive_duration);
    }
    thread_data.in_callback = FALSE;
}

static void
peak_general_listener_fast_reap_unwound(gpointer stack_address)
{
    while (thread_data.level > 0) {
        PeakGeneralInvocationEntry* entry =
            &thread_data.entries[thread_data.level - 1];
        if (entry->fast_dispatch) {
            if (entry->stack_address == NULL ||
                (guint8*)entry->stack_address > (guint8*)stack_address ||
                (entry->stack_address == stack_address &&
                 gum_interceptor_peak_unwind_frame_is_live(
                     entry->function_context, entry->stack_address))) {
                break;
            }
        } else if (
            gum_interceptor_peak_invocation_stack_entry_matches(
                entry->gum_stack_depth,
                entry->function_context,
                entry->stack_address)) {
            break;
        }

        thread_data.level--;
        peak_general_listener_abandon_entry(
            &thread_data,
            &thread_data.entries[thread_data.level]);
    }
}

static void
peak_general_listener_reap_known_unwound(void)
{
    while (thread_data.level > 0) {
        PeakGeneralInvocationEntry* entry =
            &thread_data.entries[thread_data.level - 1];
        gboolean live;

        if (entry->fast_dispatch) {
            live = entry->stack_address == NULL ||
                gum_interceptor_peak_unwind_frame_is_live(
                    entry->function_context, entry->stack_address);
        } else {
            live = gum_interceptor_peak_invocation_stack_entry_matches(
                entry->gum_stack_depth,
                entry->function_context,
                entry->stack_address);
        }
        if (live) {
            break;
        }
        thread_data.level--;
        peak_general_listener_abandon_entry(
            &thread_data,
            &thread_data.entries[thread_data.level]);
    }
}

static GumPeakFastEnterResult PEAK_LISTENER_FAST_DISPATCH_SECTION
peak_general_listener_fast_on_enter(gpointer user_data,
                                    gpointer function_context,
                                    gpointer stack_address,
                                    gpointer caller_return_address,
                                    guint gum_stack_depth)
{
    PeakGeneralListener* self = user_data;

    if (G_UNLIKELY(thread_data.in_callback) ||
        (G_UNLIKELY(pthread_listener_current_thread_excluded())
#ifdef PEAK_ATTACH_RUNTIME
         && (GumInvocationListener*)self != peak_calibration_listener
#endif
        ) ||
        G_UNLIKELY(thread_data.fast_ignore_level != 0) ||
        G_UNLIKELY(atomic_load_explicit(&peak_general_callbacks_suspended,
                                        memory_order_acquire))) {
        return GUM_PEAK_FAST_ENTER_SKIP;
    }

    if (G_UNLIKELY(!thread_data.initialized)) {
        return GUM_PEAK_FAST_ENTER_FALLBACK;
    }
    if (G_UNLIKELY(!thread_data.self_mapped_valid)) {
        peak_general_listener_note_dropped_current_thread();
        return GUM_PEAK_FAST_ENTER_SKIP;
    }

    thread_data.in_callback = TRUE;
    size_t index = thread_data.self_mapped_id;
    if (G_UNLIKELY(
            !peak_general_listener_fast_active_add(self, index))) {
        thread_data.in_callback = FALSE;
        return GUM_PEAK_FAST_ENTER_FALLBACK;
    }
    peak_general_listener_fast_reap_unwound(stack_address);

    PeakGeneralInvocationEntry* entry =
        peak_general_listener_push_invocation(NULL);
    entry->listener = self;
    entry->function_context = function_context;
    entry->caller_return_address = caller_return_address;
    entry->stack_address = stack_address;
    entry->gum_stack_depth = gum_stack_depth;
    entry->fast_dispatch = TRUE;

    gulong current_num_calls = peak_general_listener_num_calls_increment(
        self, peak_general_listener_num_calls_slot(self, index));
#ifdef PEAK_ATTACH_RUNTIME
    if ((GumInvocationListener*)self == peak_calibration_listener)
        peak_calibration_callbacks++;
#endif

    if (G_UNLIKELY(peak_general_listener_try_publish_detach_count_request(
            self,
            current_num_calls))) {
        peak_general_listener_controller_wake();
    }

    entry->start_ns = peak_general_listener_monotonic_ns();
    thread_data.in_callback = FALSE;
    return GUM_PEAK_FAST_ENTER_INVOKE;
}

#if GUM_PEAK_FAST_LISTENER_VERSION >= 9
static gpointer
peak_general_listener_fast_translate_return_address(gpointer code_address)
{
    /* Keep entries intact throughout both unwind phases. In particular,
     * handler search must not release the lifetime or timing record. */
    for (gulong level = thread_data.level; level > 0; level--) {
        PeakGeneralInvocationEntry* entry = &thread_data.entries[level - 1];
        if (entry->fast_dispatch) {
            gpointer translated =
                gum_interceptor_peak_translate_fast_return_address(
                    entry->function_context,
                    entry->caller_return_address,
                    code_address);
            if (translated != NULL) {
                return translated;
            }
        }
    }
    return NULL;
}
#endif

static gboolean PEAK_LISTENER_FAST_DISPATCH_SECTION
peak_general_listener_fast_on_leave(gpointer user_data,
                                    gpointer function_context,
                                    gpointer stack_address,
                                    guint* gum_stack_depth_out,
                                    gpointer* caller_return_address_out)
{
    PeakGeneralListener* expected_listener = user_data;
    gpointer caller_return_address = NULL;

    if (G_UNLIKELY(thread_data.in_callback) ||
        G_UNLIKELY(!thread_data.initialized)) {
        *gum_stack_depth_out = 0;
        *caller_return_address_out = NULL;
        return FALSE;
    }

    thread_data.in_callback = TRUE;
    while (thread_data.level > 0 &&
           (thread_data.entries[thread_data.level - 1].listener !=
                expected_listener ||
            thread_data.entries[thread_data.level - 1].function_context !=
                function_context ||
            thread_data.entries[thread_data.level - 1].stack_address !=
                stack_address)) {
        thread_data.level--;
        peak_general_listener_abandon_entry(
            &thread_data,
            &thread_data.entries[thread_data.level]);
    }

    if (G_UNLIKELY(thread_data.level == 0)) {
        thread_data.in_callback = FALSE;
        *gum_stack_depth_out = 0;
        *caller_return_address_out = NULL;
        return FALSE;
    }

    PeakGeneralInvocationEntry entry =
        thread_data.entries[thread_data.level - 1];
    thread_data.level--;
    caller_return_address = entry.caller_return_address;
    *gum_stack_depth_out = entry.gum_stack_depth;

    PeakGeneralListener* self = entry.listener;
    size_t index = thread_data.self_mapped_id;

    if (G_LIKELY(self == expected_listener) &&
        !atomic_load_explicit(&peak_general_callbacks_suspended,
                              memory_order_acquire)) {
        guint64 end_ns = peak_general_listener_monotonic_ns();
#ifdef PEAK_HAVE_FORK_PROFILE
        if (G_UNLIKELY(entry.start_ns == 0)) {
            /* A frame entered before fork retains its return address only. */
            goto release_frame;
        }
#endif
        gdouble duration =
            (gdouble)(end_ns - entry.start_ns) * 1e-9;
        gdouble exclusive_duration =
            peak_general_listener_exclusive_duration(duration,
                                                     entry.child_time);
        peak_general_listener_record_timing(
            self, index, duration, exclusive_duration);
        if (thread_data.level > 0) {
            thread_data.entries[thread_data.level - 1].child_time += duration;
        }
        if (G_UNLIKELY(self->checkpoint_shadow != NULL)) {
            int saved_errno = errno;
            peak_general_listener_checkpoint_shadow_update(
                &self->checkpoint_shadow[index],
                duration,
                exclusive_duration);
            errno = saved_errno;
        }
    }

#ifdef PEAK_HAVE_FORK_PROFILE
release_frame:
#endif
#if defined(__aarch64__)
    caller_return_address =
        gum_sign_code_pointer(caller_return_address);
#endif
    peak_general_listener_fast_active_remove(self, index);
    gboolean release_required =
        atomic_load_explicit(&self->fast_lifetime_closing,
                             memory_order_acquire) != 0;
    thread_data.in_callback = FALSE;
    *caller_return_address_out = caller_return_address;
    return release_required;
}

static gboolean PEAK_LISTENER_FAST_DISPATCH_SECTION
peak_general_listener_fast_is_direct_leave(gpointer user_data,
                                           gpointer function_context,
                                           gpointer stack_address)
{
    PeakGeneralListener* expected_listener = user_data;

    if (!thread_data.initialized || thread_data.level == 0) {
        return FALSE;
    }

    /*
     * A non-local unwind may bypass one or more direct leave trampolines.
     * Gum has no invocation-stack entry for any of those direct frames, so
     * routing a surviving outer frame through Gum's generic leave path would
     * read an unrelated or empty invocation-stack entry.  Search only the
     * entries before completing the matching frame. Gum snapshots its
     * invocation-stack depth on each direct entry, so the overlay can also
     * discard any bypassed generic entries before continuing the direct
     * return.
     */
    for (gulong level = thread_data.level; level > 0; level--) {
        PeakGeneralInvocationEntry* entry =
            &thread_data.entries[level - 1];

        if (entry->listener == expected_listener &&
            entry->fast_dispatch &&
            entry->function_context == function_context &&
            entry->stack_address == stack_address) {
            return TRUE;
        }
    }
    return FALSE;
}

static guint PEAK_LISTENER_FAST_DISPATCH_SECTION
peak_general_listener_fast_active_count(gpointer user_data)
{
    PeakGeneralListener* self = user_data;
    guint64 total = 0;

    for (size_t i = 0; i < self->fast_stats_capacity; i++) {
        total += atomic_load_explicit(
            peak_general_listener_fast_active_slot(self, i),
            memory_order_relaxed);
    }
    return total <= G_MAXUINT ? (guint)total : G_MAXUINT;
}

static guint
peak_general_listener_fast_active_close(gpointer user_data)
{
    PeakGeneralListener* self = user_data;
    guint64 total = 0;

    /*
     * Stop new abandon readers, then wait for any reader that committed to
     * the pre-seed side. A later abandon waits for release_required and owns
     * one of the frames counted below.
     */
    atomic_store_explicit(&self->fast_lifetime_closing,
                          1,
                          memory_order_seq_cst);
    while (atomic_load_explicit(&self->fast_lifetime_abandoners,
                                memory_order_seq_cst) != 0) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        atomic_store_explicit(
            &peak_general_listener_test_fast_close_waiting,
            1,
            memory_order_release);
#endif
#if defined(__x86_64__) || defined(__amd64__)
        __asm__ volatile("pause");
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    for (size_t i = 0; i < self->fast_stats_capacity; i++) {
        total += atomic_load_explicit(
            peak_general_listener_fast_active_slot(self, i),
            memory_order_acquire);
    }
#ifdef PEAK_ENABLE_TEST_HOOKS
    peak_general_listener_test_fast_pause(
        &peak_general_listener_test_fast_close_pause,
        &peak_general_listener_test_fast_close_held,
        &peak_general_listener_test_fast_close_released);
#endif
    return total <= G_MAXUINT ? (guint)total : G_MAXUINT;
}

static void
peak_general_listener_fast_active_reset(gpointer user_data)
{
    PeakGeneralListener* self = user_data;

    for (size_t i = 0; i < self->fast_stats_capacity; i++) {
        atomic_store_explicit(
            peak_general_listener_fast_active_slot(self, i),
            0,
            memory_order_release);
    }
    atomic_store_explicit(&self->fast_lifetime_abandoners,
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&self->fast_lifetime_closing,
                          0,
                          memory_order_release);
}

GumAttachReturn
peak_general_listener_gum_attach_target(
    GumInterceptor* target_interceptor,
    gpointer address,
    GumInvocationListener* listener,
    const PeakGumTargetAttachPlan* plan)
{
    if (PEAKGENERAL_IS_LISTENER(listener) &&
        !peak_general_listener_is_ready(PEAKGENERAL_LISTENER(listener))) {
        return GUM_ATTACH_WRONG_SIGNATURE;
    }

    /* Darwin prepares Gum contexts while peers run, then commits only their
     * entry bytes in the held mutation window. Never install twice. */
    if (peak_general_listener_initial_mutation_is_staged())
        return GUM_ATTACH_OK;

    GumAttachReturn status =
        peak_gum_interceptor_attach_target(target_interceptor,
                                           address,
                                           listener,
                                           plan);

    if (status == GUM_ATTACH_OK && PEAKGENERAL_IS_LISTENER(listener)) {
        PeakGeneralListener* self = PEAKGENERAL_LISTENER(listener);
#if GUM_PEAK_FAST_LISTENER_VERSION >= 9
        self->fast_dispatch_enabled =
            gum_interceptor_peak_enable_fast_listener(
                target_interceptor,
                address,
                listener,
                &self->fast_listener);
#else
        /* Earlier direct-dispatch ABIs cannot expose PEAK's private return
         * PCs to the unwinder. The generic Gum path retains that metadata. */
        self->fast_dispatch_enabled = FALSE;
#endif
        if (!self->fast_dispatch_enabled) {
            peak_log_debug(
                "[peak] Gum direct listener dispatch unavailable for hook %lu; using generic dispatch\n",
                (unsigned long)self->hook_id);
        }
    }

    return status;
}

static gboolean
peak_general_listener_prepare_fast_detach(
    GumInterceptor* target_interceptor,
    gpointer address,
    GumInvocationListener* listener)
{
    PeakGeneralListener* self = PEAKGENERAL_LISTENER(listener);

    return !self->fast_dispatch_enabled ||
           gum_interceptor_peak_prepare_fast_detach(target_interceptor,
                                                    address,
                                                    listener);
}

void
peak_general_listener_fast_ignore_current_thread(void)
{
    thread_data.fast_ignore_level++;
}

void
peak_general_listener_fast_unignore_current_thread(void)
{
    if (thread_data.fast_ignore_level > 0) {
        thread_data.fast_ignore_level--;
    }
}

static void
peak_general_listener_class_init(PeakGeneralListenerClass* klass)
{
    (void)PEAKGENERAL_IS_LISTENER;
    (void)glib_autoptr_cleanup_PeakGeneralListener;
}

static void
peak_general_listener_iface_init(gpointer g_iface,
                                 gpointer iface_data)
{
    GumInvocationListenerInterface* iface = g_iface;

    iface->on_enter = peak_general_listener_on_enter;
    iface->on_leave = peak_general_listener_on_leave;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_general_listener_test_mapping_countdown = -1;

static void
peak_general_listener_test_fast_pause(_Atomic int* pause,
                                      _Atomic int* held,
                                      _Atomic int* released)
{
    if (atomic_load_explicit(pause, memory_order_acquire) == 0) {
        return;
    }
    atomic_store_explicit(held, 1, memory_order_release);
    while (atomic_load_explicit(released, memory_order_acquire) == 0) {
        sched_yield();
    }
    atomic_store_explicit(pause, 0, memory_order_release);
}

PEAK_API void
peak_general_listener_test_fast_close_pause_enable(void)
{
    atomic_store_explicit(&peak_general_listener_test_fast_abandon_waiting,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_close_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_close_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_close_pause,
                          1,
                          memory_order_release);
}

PEAK_API int
peak_general_listener_test_fast_close_is_held(void)
{
    return atomic_load_explicit(&peak_general_listener_test_fast_close_held,
                                memory_order_acquire);
}

PEAK_API void
peak_general_listener_test_fast_close_release(void)
{
    atomic_store_explicit(&peak_general_listener_test_fast_close_released,
                          1,
                          memory_order_release);
}

PEAK_API void
peak_general_listener_test_fast_abandon_pause_enable(void)
{
    atomic_store_explicit(&peak_general_listener_test_fast_abandon_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_abandon_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_abandon_pause,
                          1,
                          memory_order_release);
}

PEAK_API int
peak_general_listener_test_fast_abandon_is_held(void)
{
    return atomic_load_explicit(&peak_general_listener_test_fast_abandon_held,
                                memory_order_acquire);
}

PEAK_API void
peak_general_listener_test_fast_abandon_release(void)
{
    atomic_store_explicit(&peak_general_listener_test_fast_abandon_released,
                          1,
                          memory_order_release);
}

PEAK_API int
peak_general_listener_test_fast_abandon_waiting_count(void)
{
    return atomic_load_explicit(
        &peak_general_listener_test_fast_abandon_waiting,
        memory_order_acquire);
}

PEAK_API void
peak_general_listener_test_fast_preclose_pause_enable(void)
{
    atomic_store_explicit(&peak_general_listener_test_fast_close_waiting,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_preclose_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_preclose_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_general_listener_test_fast_preclose_pause,
                          1,
                          memory_order_release);
}

PEAK_API int
peak_general_listener_test_fast_preclose_is_held(void)
{
    return atomic_load_explicit(&peak_general_listener_test_fast_preclose_held,
                                memory_order_acquire);
}

PEAK_API void
peak_general_listener_test_fast_preclose_release(void)
{
    atomic_store_explicit(&peak_general_listener_test_fast_preclose_released,
                          1,
                          memory_order_release);
}

PEAK_API int
peak_general_listener_test_fast_close_is_waiting(void)
{
    return atomic_load_explicit(&peak_general_listener_test_fast_close_waiting,
                                memory_order_acquire);
}

PEAK_API GumAttachReturn
peak_general_listener_test_gum_attach_target(
    GumInterceptor* target_interceptor,
    gpointer address,
    GumInvocationListener* listener,
    const struct _PeakGumTargetAttachPlan* plan)
{
    return peak_general_listener_gum_attach_target(target_interceptor,
                                                   address,
                                                   listener,
                                                   plan);
}

PEAK_API void
peak_general_listener_test_release_current_thread_state(void)
{
    peak_general_listener_release_current_thread_state();
}
#endif

static gpointer
peak_general_listener_map_zeroed(gsize n_blocks,
                                 gsize n_block_bytes,
                                 size_t* mapping_size_out)
{
    gpointer mapping;
    size_t mapping_size;

    if (mapping_size_out != NULL) {
        *mapping_size_out = 0;
    }
    if (n_blocks == 0 || n_block_bytes == 0 ||
        n_blocks > G_MAXSIZE / n_block_bytes) {
        errno = EINVAL;
        return NULL;
    }

#ifdef PEAK_ENABLE_TEST_HOOKS
    {
        int remaining = atomic_load_explicit(
            &peak_general_listener_test_mapping_countdown,
            memory_order_relaxed);

        if (remaining == 0) {
            errno = ENOMEM;
            return NULL;
        }
        if (remaining > 0) {
            atomic_store_explicit(
                &peak_general_listener_test_mapping_countdown,
                remaining - 1,
                memory_order_relaxed);
        }
    }
#endif

    mapping_size = n_blocks * n_block_bytes;
    mapping = mmap(NULL,
                   mapping_size,
                   PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS,
                   -1,
                   0);
    if (mapping == MAP_FAILED) {
        return NULL;
    }
    if (mapping_size_out != NULL) {
        *mapping_size_out = mapping_size;
    }
    return mapping;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
void
peak_general_listener_test_fail_mapping_after(int successful_mappings)
{
    atomic_store_explicit(&peak_general_listener_test_mapping_countdown,
                          successful_mappings,
                          memory_order_relaxed);
}
#endif

gboolean
peak_general_listener_is_ready(const PeakGeneralListener* self)
{
    return self != NULL && self->fast_active != NULL &&
           self->fast_stats_capacity != 0 &&
           self->fast_stats_capacity <=
               G_MAXSIZE / PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE &&
           self->fast_stats_mapping_size ==
               self->fast_stats_capacity *
                   PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE &&
           self->num_calls == (gulong*)((guint8*)self->fast_active + 8) &&
           self->total_time ==
               (_Atomic double*)((guint8*)self->fast_active + 16) &&
           self->exclusive_time ==
               (_Atomic double*)((guint8*)self->fast_active + 24) &&
           self->max_time ==
               (_Atomic float*)((guint8*)self->fast_active + 32) &&
           self->min_time ==
               (_Atomic float*)((guint8*)self->fast_active + 36) &&
           self->timed_calls ==
               (_Atomic gulong*)((guint8*)self->fast_active + 40);
}

static void
peak_general_listener_init(PeakGeneralListener* self)
{
    size_t total_count = peak_max_num_threads;
    g_mutex_init(&self->retired_mutex);
    self->retired_mutex_initialized = TRUE;
    atomic_init(&self->calls_seen, 0);
    atomic_init(&self->callback_hook_control, PEAK_HOOK_UNRESOLVED);
    atomic_init(&self->fast_lifetime_closing, 0);
    atomic_init(&self->fast_lifetime_abandoners, 0);
    self->fast_listener = (GumPeakFastListener){
        .version = GUM_PEAK_FAST_LISTENER_VERSION,
        .on_enter = peak_general_listener_fast_on_enter,
        .on_leave = peak_general_listener_fast_on_leave,
        .is_direct_leave = peak_general_listener_fast_is_direct_leave,
        .active_count = peak_general_listener_fast_active_count,
        .active_close = peak_general_listener_fast_active_close,
        .active_reset = peak_general_listener_fast_active_reset,
#if GUM_PEAK_FAST_LISTENER_VERSION >= 9
        .translate_return_address =
            peak_general_listener_fast_translate_return_address,
#endif
        .user_data = self,
        .listener_instance = GUM_INVOCATION_LISTENER(self),
#if defined(__APPLE__)
        .dispatch_start = NULL,
        .dispatch_size = 0,
#else
        .dispatch_start =
            (gpointer)__start_peak_listener_fast_dispatch,
        .dispatch_size =
            (gsize)(__stop_peak_listener_fast_dispatch -
                    __start_peak_listener_fast_dispatch),
#endif
        .enabled = 0,
    };
    /*
     * Keep one thread's steady-state counters in one cache line.  The previous
     * structure-of-arrays layout padded every field to a separate line, which
     * avoided inter-thread false sharing but made each callback dirty six
     * lines.  These offset pointers preserve the existing accessors while
     * reducing the per-call working set to one private line. Keep this
     * long-lived callback storage in its own anonymous mapping so unrelated
     * allocator-heap activity cannot recycle or trim its backing pages.
     */
    self->fast_stats_capacity = 0;
    self->fast_stats_mapping_size = 0;
    self->fast_stats_errno = 0;
    self->fast_active = peak_general_listener_map_zeroed(
        total_count,
        PEAK_GENERAL_LISTENER_CACHE_LINE_SIZE,
        &self->fast_stats_mapping_size);
    self->fast_dispatch_enabled = FALSE;
    if (self->fast_active != NULL) {
        self->fast_stats_capacity = total_count;
        guint8* fast_stats = (guint8*)self->fast_active;
        self->num_calls = (gulong*)(fast_stats + 8);
        self->total_time = (_Atomic double*)(fast_stats + 16);
        self->exclusive_time = (_Atomic double*)(fast_stats + 24);
        self->max_time = (_Atomic float*)(fast_stats + 32);
        self->min_time = (_Atomic float*)(fast_stats + 36);
        self->timed_calls = (_Atomic gulong*)(fast_stats + 40);
        for (size_t index = 0; index < self->fast_stats_capacity; index++) {
            atomic_init(peak_general_listener_fast_active_slot(self, index),
                        0);
            atomic_init(peak_general_listener_total_time_slot(self, index),
                        0.0);
            atomic_init(peak_general_listener_exclusive_time_slot(self, index),
                        0.0);
            atomic_init(peak_general_listener_max_time_slot(self, index),
                        0.0f);
            atomic_init(peak_general_listener_min_time_slot(self, index),
                        0.0f);
            atomic_init(peak_general_listener_timed_calls_slot(self, index), 0);
        }
    } else {
        self->fast_stats_errno = errno;
        self->num_calls = NULL;
        self->total_time = NULL;
        self->exclusive_time = NULL;
        self->max_time = NULL;
        self->min_time = NULL;
        self->timed_calls = NULL;
        self->checkpoint_shadow = NULL;
        self->checkpoint_shadow_mapping_size = 0;
        return;
    }
    self->checkpoint_shadow = NULL;
    self->checkpoint_shadow_mapping_size = 0;
    if (peak_exec_checkpoint_enabled_at_startup != NULL &&
        peak_exec_checkpoint_enabled_at_startup()) {
        /*
         * Checkpoint sampling is optional. If this separate mapping cannot be
         * created, normal listener accounting remains usable and exec
         * checkpoint capture fails closed through the existing NULL check.
         */
        self->checkpoint_shadow = peak_general_listener_map_zeroed(
            total_count,
            sizeof(*self->checkpoint_shadow),
            &self->checkpoint_shadow_mapping_size);
        if (self->checkpoint_shadow != NULL) {
            for (size_t index = 0; index < total_count; index++) {
                atomic_init(&self->checkpoint_shadow[index].sequence, 0);
                atomic_init(&self->checkpoint_shadow[index].invalid, 0);
            }
        }
    }
}

void
peak_general_listener_free(PeakGeneralListener* self)
{
    if (self->fast_active != NULL && self->fast_stats_mapping_size != 0) {
        (void)munmap(self->fast_active, self->fast_stats_mapping_size);
    }
    self->fast_active = NULL;
    self->fast_stats_capacity = 0;
    self->fast_stats_mapping_size = 0;
    self->fast_stats_errno = 0;
    self->num_calls = NULL;
    self->total_time = NULL;
    self->exclusive_time = NULL;
    self->max_time = NULL;
    self->min_time = NULL;
    self->timed_calls = NULL;
    if (self->checkpoint_shadow != NULL &&
        self->checkpoint_shadow_mapping_size != 0) {
        (void)munmap(self->checkpoint_shadow,
                     self->checkpoint_shadow_mapping_size);
    }
    self->checkpoint_shadow = NULL;
    self->checkpoint_shadow_mapping_size = 0;
    if (self->retired_mutex_initialized) {
        g_mutex_clear(&self->retired_mutex);
        self->retired_mutex_initialized = FALSE;
    }
}

static volatile guint64 peak_general_overhead_dummy_sink;

__attribute__((noinline)) static void peak_general_overhead_dummy_func()
{
    /*
     * Keep calibration focused on listener cost.  nanosleep() has
     * microsecond-scale scheduler jitter on many systems, which swamps the
     * callback delta and can make the adaptive policy believe a ~200 ns
     * callback costs several microseconds.
     */
    peak_general_overhead_dummy_sink =
        peak_general_overhead_dummy_sink * G_GUINT64_CONSTANT(6364136223846793005) +
        G_GUINT64_CONSTANT(1442695040888963407);
}

/* Listener attachment. */
static void
peak_general_overhead_bootstrapping()
{
    gboolean startup_attach_can_skip_stop;
    GumInvocationListener* listener_bootstrapping =
        g_object_new(PEAKGENERAL_TYPE_LISTENER, NULL);
    PEAKGENERAL_LISTENER(listener_bootstrapping)->hook_id = 0;
    if (!peak_general_listener_is_ready(
            PEAKGENERAL_LISTENER(listener_bootstrapping))) {
        g_printerr("[peak] skipping overhead calibration: unable to allocate listener statistics: %s\n",
                   g_strerror(PEAKGENERAL_LISTENER(listener_bootstrapping)
                                  ->fast_stats_errno));
        peak_general_listener_free(
            PEAKGENERAL_LISTENER(listener_bootstrapping));
        g_object_unref(listener_bootstrapping);
        peak_general_overhead = 0.0;
        return;
    }

    PeakDetachRequest mutation_request = {
        .hook_id = 0,
        .symbol_name = "peak_general_overhead_dummy_func",
        .function_address = &peak_general_overhead_dummy_func,
        .interceptor = interceptor,
        .listener = listener_bootstrapping,
        .operation = PEAK_DETACH_OPERATION_ATTACH
    };
    PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;

    /*
     * Calibration runs during PEAK activation: normally before application
     * main and PMPI_Init, or after PMPI_Init under the explicit post-init
     * policy. When the process still has one task, Gum can mutate directly;
     * starting the auto backend's helper here would fork every MPI rank during
     * fragile startup.
     */
    startup_attach_can_skip_stop =
        peak_general_listener_startup_attach_can_skip_stop();
    peak_gum_module_mutation_begin();
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_prepare_hook_mutation(&mutation_request,
                                                      &detach_status)) {
        peak_log_debug("[peak] skipping overhead calibration Gum attach: %s\n",
                   peak_detach_controller_status_string(detach_status));
        peak_general_listener_free(PEAKGENERAL_LISTENER(listener_bootstrapping));
        g_object_unref(listener_bootstrapping);
        peak_general_overhead = 0.0;
        peak_gum_module_mutation_end();
        return;
    }

    GumAttachReturn attach_status = GUM_ATTACH_OK;
    if (!peak_general_listener_initial_mutation_is_staged()) {
        gum_interceptor_begin_transaction(interceptor);
        attach_status = peak_general_listener_gum_attach_target(
                interceptor, &peak_general_overhead_dummy_func,
                listener_bootstrapping, NULL);
        gum_interceptor_end_transaction(interceptor);
    }
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_finish_hook_mutation(&mutation_request,
                                                     &detach_status)) {
        peak_detach_controller_abort_after_failed_finish("overhead attach finish",
                                                        detach_status);
    }
    peak_gum_module_mutation_end();

    if (attach_status != GUM_ATTACH_OK) {
        g_printerr("[peak] overhead calibration Gum attach failed, status=%d\n",
                   attach_status);
        peak_general_listener_free(PEAKGENERAL_LISTENER(listener_bootstrapping));
        g_object_unref(listener_bootstrapping);
        peak_general_overhead = 0.0;
        return;
    }

    const guint n_tests = 1000;
    const guint calls_per_test = 32;
    double* time = g_new(double, n_tests * 2);
    /* A patched entry can run code that is invisible to LTO. Use the same
     * indirect call in both samples so the optimizer must allow side effects. */
    void (*volatile calibrate)(void) = peak_general_overhead_dummy_func;
#ifdef PEAK_ATTACH_RUNTIME
    peak_calibration_listener = listener_bootstrapping;
    peak_calibration_callbacks = 0;
    pthread_listener_calibration_begin();
#endif
    for (guint i = 0; i < n_tests; i++) {
        time[n_tests + i] = peak_second();
        for (guint call = 0; call < calls_per_test; call++) {
            calibrate();
        }
        time[n_tests + i] =
            (peak_second() - time[n_tests + i]) / calls_per_test;
    }

#ifdef PEAK_ATTACH_RUNTIME
    guint calibration_callbacks = peak_calibration_callbacks;
    peak_calibration_listener = NULL;
    pthread_listener_calibration_end();
#endif
    mutation_request.listener = listener_bootstrapping;
    mutation_request.operation = PEAK_DETACH_OPERATION_DETACH;
    startup_attach_can_skip_stop =
        peak_general_listener_startup_attach_can_skip_stop();
    peak_gum_module_mutation_begin();
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_prepare_hook_mutation(&mutation_request,
                                                      &detach_status)) {
        g_printerr("[peak] fatal overhead calibration Gum detach prepare failed after attach: %s\n",
                   peak_detach_controller_status_string(detach_status));
        peak_general_overhead = 0.0;
        g_free(time);
        peak_detach_controller_abort_after_failed_finish("overhead detach prepare",
                                                        detach_status);
    }
    gboolean physical_calibration_detach =
        peak_general_listener_initial_mutation_is_staged();
    if (!physical_calibration_detach) {
        if (!peak_general_listener_prepare_fast_detach(
                interceptor, &peak_general_overhead_dummy_func,
                listener_bootstrapping)) {
            peak_detach_controller_abort_after_failed_finish(
                "overhead fast detach preparation", PEAK_DETACH_STATUS_ERROR);
            _exit(128);
        }
        gum_interceptor_begin_transaction(interceptor);
        gum_interceptor_detach(interceptor, listener_bootstrapping);
        gum_interceptor_end_transaction(interceptor);
    }
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_finish_hook_mutation(&mutation_request,
                                                     &detach_status)) {
        peak_detach_controller_abort_after_failed_finish("overhead detach finish",
                                                        detach_status);
    }
    peak_gum_module_mutation_end();
    if (!physical_calibration_detach &&
        !peak_general_controller_flush_teardown()) {
        g_printerr("[peak] overhead calibration Gum teardown did not flush; leaving bootstrap listener alive\n");
        g_free(time);
        return;
    }
    if (!physical_calibration_detach) {
        peak_general_listener_free(PEAKGENERAL_LISTENER(listener_bootstrapping));
        g_object_unref(listener_bootstrapping);
    }
    /* A physical-only detach retains the Gum context and its listener state;
     * its restored entry bytes make the following baseline calls unhooked. */

    for (guint i = 0; i < n_tests; i++) {
        time[i] = peak_second();
        for (guint call = 0; call < calls_per_test; call++) {
            calibrate();
        }
        time[i] = (peak_second() - time[i]) / calls_per_test;
    }

    peak_general_overhead = (median_double(&time[n_tests], n_tests) - median_double(&time[0], n_tests));
    if (peak_general_overhead <= 0.0) {
        peak_general_overhead = peak_general_overhead_floor;
    }
#ifdef PEAK_ATTACH_RUNTIME
    peak_log_info("[peak] attach overhead calibration: callbacks=%u excluded=%d cost_seconds=%.9g\n",
        calibration_callbacks, pthread_listener_current_thread_excluded(), peak_general_overhead);
    if (calibration_callbacks != n_tests * calls_per_test) {
        peak_log_warn("[peak] attach overhead calibration did not exercise every profiling callback\n");
    }
#endif
    g_free(time);
}

static void
peak_general_listener_configure_detach_threshold(void)
{
    if (peak_hook_address_count == 0) {
        return;
    }

    peak_detach_count_overridden =
        peak_general_listener_parse_detach_count_override(&peak_detach_count);
    gboolean need_overhead_calibration =
        peak_detach_cost > 0 ||
        heartbeat_time != 0 ||
        peak_detach_count_overridden;
    if (need_overhead_calibration) {
        peak_general_overhead_bootstrapping();
    } else {
        peak_general_overhead = 0.0;
    }
    if (!peak_detach_count_overridden && peak_detach_cost > 0) {
        if (peak_general_overhead > 0.0) {
            peak_detach_count =
                (peak_detach_cost > peak_general_overhead) ?
                    peak_detach_cost / peak_general_overhead :
                    1;
        } else {
            peak_detach_count = G_MAXULONG;
        }
    }
    peak_need_detach[0] = false;
}

static gpointer
peak_general_listener_use_selector_resolution(
    const char* selector,
    PeakTargetResolveResult result,
    PeakTargetResolution* resolution,
    char** demangled_name,
    gboolean* terminal)
{
    gpointer address = NULL;

    *terminal = FALSE;

    if (result == PEAK_TARGET_RESOLVE_UNIQUE) {
        PeakTargetSymbolCandidate* candidate =
            g_ptr_array_index(resolution->candidates, 0);
        address = candidate->address;
        *demangled_name = peak_target_resolver_format_display_name(
            selector, candidate->demangled);
    } else if (result == PEAK_TARGET_RESOLVE_AMBIGUOUS) {
        peak_log_warn("[peak] ambiguous target selector; refusing to attach '%s' (%u candidates). Use a full signature or exact mangled name with module!symbol\n",
                      selector != NULL ? selector : "<null>",
                      resolution->candidates->len);
        for (gsize i = 0; i < resolution->candidates->len; i++) {
            const PeakTargetSymbolCandidate* candidate =
                g_ptr_array_index(resolution->candidates, i);
            peak_log_info(
                "address=%p module=%s mangled=%s demangled=%s\n",
                candidate->address,
                candidate->module,
                candidate->mangled,
                candidate->demangled);
        }
        *terminal = TRUE;
    } else if (result == PEAK_TARGET_RESOLVE_INVALID) {
        g_printerr("[peak] invalid target selector; refusing to attach: %s\n",
                   selector != NULL ? selector : "<null>");
        *terminal = TRUE;
    }
    return address;
}

static void
peak_general_listener_publish_initial_attach(const PeakDetachRequest* request,
                                             GumAttachReturn attach_status)
{
    size_t i = request->hook_id;
    if (attach_status == GUM_ATTACH_OK) {
        hook_address[i] = request->function_address;
        array_listener[i] = request->listener;
        array_listener_gum_detached[i] = FALSE;
        array_listener_gum_detach_flushed[i] = TRUE;
        peak_general_controller_set_state_unlocked(i, PEAK_HOOK_ATTACHED);
        return;
    }

    g_printerr("[peak] Gum initial attach failed for hook %lu (%s), status=%d\n",
               (unsigned long)i,
               request->symbol_name != NULL ? request->symbol_name : "<unknown>",
               attach_status);
    peak_general_listener_free(PEAKGENERAL_LISTENER(request->listener));
    g_object_unref(request->listener);
    g_free(peak_demangled_strings[i]);
    peak_demangled_strings[i] = NULL;
}

static void
peak_general_listener_initial_attach_one(PeakDetachRequest request,
                                          gboolean skip_stop)
{
    PeakGumTargetAttachPlan plan;
    peak_gum_target_attach_plan(request.function_address, &plan);
    request.attach_options = &plan.options;
    request.blocked_pc_start = plan.mutation_guard_size ? plan.mutation_address : NULL;
    request.blocked_pc_size = plan.mutation_guard_size;
    PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;
    peak_gum_module_mutation_begin();
    if (!skip_stop &&
        !peak_detach_controller_prepare_hook_mutation(&request, &detach_status)) {
        size_t i = request.hook_id;
        g_printerr("[peak] skipping initial Gum attach for hook %lu (%s): %s\n",
                   (unsigned long)i,
                   request.symbol_name != NULL ? request.symbol_name : "<unknown>",
                   peak_detach_controller_status_string(detach_status));
        g_free(peak_demangled_strings[i]);
        peak_demangled_strings[i] = NULL;
        peak_general_listener_free(PEAKGENERAL_LISTENER(request.listener));
        g_object_unref(request.listener);
        peak_gum_module_mutation_end();
        return;
    }

    GumAttachReturn attach_status = GUM_ATTACH_OK;
    if (!peak_general_listener_initial_mutation_is_staged()) {
        gum_interceptor_begin_transaction(interceptor);
        attach_status = peak_general_listener_gum_attach_target(
            interceptor, request.function_address, request.listener, &plan);
        gum_interceptor_end_transaction(interceptor);
    }
    if (!skip_stop &&
        !peak_detach_controller_finish_hook_mutation(&request, &detach_status)) {
        peak_detach_controller_abort_after_failed_finish("initial attach finish",
                                                         detach_status);
    }
    peak_gum_module_mutation_end();
    peak_general_listener_publish_initial_attach(&request, attach_status);
}

#if defined(GUM_PEAK_REDIRECT_RESOLVER_API_VERSION) && \
    defined(GUM_PEAK_MAX_PROLOGUE_SIZE) && defined(__linux__) && \
    (defined(__x86_64__) || defined(__amd64__)) && !defined(PEAK_ATTACH_RUNTIME)
#define PEAK_STARTUP_PATCH_CHECK_UNDER_STOP 1
static gboolean
peak_general_listener_initial_attach_batch_ranges_still_disjoint(
    const PeakDetachRequest* requests, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        uintptr_t first = (uintptr_t)requests[i].function_address;
        for (size_t j = 0; j < i; ++j) {
            uintptr_t second = (uintptr_t)requests[j].function_address;
            uintptr_t lower = MIN(first, second);
            uintptr_t distance = MAX(first, second) - lower;
            if (distance < GUM_PEAK_MAX_PROLOGUE_SIZE) {
                gpointer canonical = NULL;
                if (!gum_interceptor_peak_resolve_redirect_chain(
                        interceptor, (gpointer)first, &canonical) ||
                    canonical != (gpointer)first ||
                    !gum_interceptor_peak_resolve_redirect_chain(
                        interceptor, (gpointer)second, &canonical) ||
                    canonical != (gpointer)second ||
                    !peak_general_listener_startup_patch_fits(
                        (gconstpointer)lower, distance))
                    return FALSE;
            }
        }
    }
    return TRUE;
}
#endif

static void
peak_general_listener_initial_attach_batch(
    const PeakDetachRequest* requests, const PeakGumTargetAttachPlan* plans,
    size_t count, gboolean skip_stop)
{
    if (count < 2 || skip_stop ||
        !peak_detach_controller_strict_batch_supported()) {
        for (size_t i = 0; i < count; ++i)
            peak_general_listener_initial_attach_one(requests[i], skip_stop);
        return;
    }

    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    size_t prepared = 0;
    PeakDetachBatchResult results[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    GumAttachReturn attached[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];

    peak_gum_module_mutation_begin();
    (void)peak_detach_controller_prepare_hook_mutation_batch(
        requests, count, results, &prepared, &status);
    gboolean ranges_safe = TRUE;
#ifdef PEAK_STARTUP_PATCH_CHECK_UNDER_STOP
    /* Direct Gum attach has no staged bytes, so check instruction bounds
     * after stopping peers and before allowing a close pair to be patched. */
    if (prepared == count)
        ranges_safe =
            peak_general_listener_initial_attach_batch_ranges_still_disjoint(
                requests, count);
#endif
    if (prepared != count || !ranges_safe) {
        /* Preserve singleton validation and target order when a batch cannot
         * prove every candidate safe in the same STOP window. */
        if (prepared &&
            !peak_detach_controller_finish_hook_mutation_batch(&status)) {
            peak_detach_controller_abort_after_failed_finish(
                "initial attach batch release", status);
        }
        peak_gum_module_mutation_end();
        for (size_t i = 0; i < count; ++i)
            peak_general_listener_initial_attach_one(requests[i], skip_stop);
        return;
    }

    if (peak_general_listener_initial_mutation_is_staged()) {
        for (size_t i = 0; i < count; ++i)
            attached[i] = GUM_ATTACH_OK;
    } else {
        gum_interceptor_begin_transaction(interceptor);
        for (size_t i = 0; i < count; ++i) {
            attached[i] = peak_general_listener_gum_attach_target(
                interceptor, requests[i].function_address, requests[i].listener,
                &plans[i]);
        }
        gum_interceptor_end_transaction(interceptor);
    }
    if (!peak_detach_controller_finish_hook_mutation_batch(&status)) {
        peak_detach_controller_abort_after_failed_finish("initial attach batch finish",
                                                         status);
    }
    peak_gum_module_mutation_end();

    for (size_t i = 0; i < count; ++i)
        peak_general_listener_publish_initial_attach(&requests[i], attached[i]);
}

#if defined(GUM_PEAK_REDIRECT_RESOLVER_API_VERSION) && \
    defined(GUM_PEAK_MAX_PROLOGUE_SIZE)
static gboolean
peak_general_listener_initial_attach_can_batch(
    gpointer address, PeakGumTargetAttachPlan* plan,
    const PeakDetachRequest* pending, size_t count)
{
    gpointer canonical = NULL;
    peak_gum_target_attach_plan(address, plan);
    if (plan->attach_exact_entry || plan->mutation_guard_size ||
        plan->mutation_address != address ||
        !gum_interceptor_peak_resolve_redirect_chain(interceptor, address, &canonical) ||
        canonical != address)
        return FALSE;

    uintptr_t target = (uintptr_t)address;
    if (target > UINTPTR_MAX - GUM_PEAK_MAX_PROLOGUE_SIZE)
        return FALSE;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t prior = (uintptr_t)pending[i].function_address;
        uintptr_t distance = target < prior ? prior - target : target - prior;
        if (distance < GUM_PEAK_MAX_PROLOGUE_SIZE) {
            /* Keep the 32-byte stopped-PC guard. The patch itself can use a
             * tighter bound on these pinned Linux Gum backends. */
#ifdef PEAK_STARTUP_PATCH_CHECK_UNDER_STOP
            if (distance < 16)
                return FALSE;
#else
            if (!peak_general_listener_startup_patch_fits(
                    (gconstpointer)MIN(target, prior), distance))
                return FALSE;
#endif
        }
    }
    return TRUE;
}
#endif

typedef enum {
    PEAK_SUPPORT_TARGET_WRAPPER,
    PEAK_SUPPORT_TARGET_SKIP,
    PEAK_SUPPORT_TARGET_MAIN,
    PEAK_SUPPORT_TARGET_DLOPEN
} PeakSupportTargetAction;

typedef struct {
    const char* name;
    const char* wrapper;
    PeakSupportTargetAction action;
} PeakSupportTarget;

static const PeakSupportTarget peak_support_targets[] = {
    {"MPI_Finalize", NULL, PEAK_SUPPORT_TARGET_SKIP},
    {"PMPI_Finalize", NULL, PEAK_SUPPORT_TARGET_SKIP},
    {"exit", "peak_exit", PEAK_SUPPORT_TARGET_WRAPPER},
    {"main", NULL, PEAK_SUPPORT_TARGET_MAIN},
    {"cudaLaunchKernel", "peak_cuda_launch_kernel", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cudaLaunchCooperativeKernel", "peak_cuda_launch_cooperative_kernel", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cudaLaunchCooperativeKernelMultiDevice", "peak_cuda_launch_cooperative_kernel_multiple_device", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cudaLaunchKernelEx", "peak_cuda_launch_kernel_exc", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cudaLaunchKernelExC", "peak_cuda_launch_kernel_exc", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cuLaunchKernel", "peak_cu_launch_kernel", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cuLaunchCooperativeKernel", "peak_cu_launch_cooperative_kernel", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cuLaunchCooperativeKernelMultiDevice", "peak_cu_launch_cooperative_kernel_multiple_device", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cuLaunchKernelEx", "peak_cu_launch_kernel_ex", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cudaGraphLaunch", "peak_cuda_graph_launch", PEAK_SUPPORT_TARGET_WRAPPER},
    {"cuGraphLaunch", "peak_cu_graph_launch", PEAK_SUPPORT_TARGET_WRAPPER},
    {"dlopen", NULL, PEAK_SUPPORT_TARGET_DLOPEN},
};

static const PeakSupportTarget*
peak_general_listener_support_target(const char* selector,
                                     const PeakTargetResolveRequest* resolution)
{
    const char* qualified_name = strchr(selector, '!');
    const char* name = qualified_name != NULL ? qualified_name + 1 : selector;

    for (size_t i = 0; i < G_N_ELEMENTS(peak_support_targets); i++) {
        const PeakSupportTarget* support = &peak_support_targets[i];
        if (strcmp(name, support->name) != 0)
            continue;
        /* Only recognized support names need a global address check. A DSO's
         * unrelated same-named entry must remain an ordinary profile target. */
        if (qualified_name != NULL) {
            if (resolution == NULL || resolution->result != PEAK_TARGET_RESOLVE_UNIQUE ||
                resolution->resolution.candidates == NULL ||
                resolution->resolution.candidates->len != 1)
                return NULL;
            PeakTargetSymbolCandidate* candidate = g_ptr_array_index(
                resolution->resolution.candidates, 0);
            if (candidate->address != peak_general_listener_find_function(name))
                return NULL;
        }
        return support;
    }
    return NULL;
}

#ifdef PEAK_HAVE_STARTUP_SYMBOL_SCOPE
void
peak_general_listener_startup_symbols_begin(void)
{
    static const char* const support[] = {
        "pthread_create", "pthread_join", "pthread_detach", "dlopen", "dlclose",
#ifdef HAVE_MPI
        "PMPI_Finalize",
#endif
    };
    peak_target_startup_symbols_begin();
    for (size_t i = 0; i < G_N_ELEMENTS(support); i++)
        peak_target_startup_symbols_add(support[i]);

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        const char* selector = peak_hook_strings[i];
        if (selector == NULL)
            continue;
        if (!peak_symbol_should_use_cpp_map(selector))
            peak_target_startup_symbols_add(selector);

        const char* qualified_name = strchr(selector, '!');
        const PeakSupportTarget* target = peak_general_listener_support_target(
            qualified_name != NULL ? qualified_name + 1 : selector, NULL);
        if (target == NULL)
            continue;
        if (qualified_name != NULL)
            peak_target_startup_symbols_add(target->name);
        if (target->wrapper != NULL)
            peak_target_startup_symbols_add(target->wrapper);
    }
}
#endif

#ifdef PEAK_ATTACH_RUNTIME
static gboolean
peak_general_listener_collect_startup_module(GumModule* module, gpointer data)
{
    g_ptr_array_add(data, g_object_ref(module));
    return TRUE;
}

static void
peak_general_listener_resolve_pinned_startup(PeakTargetResolveRequest* resolutions,
                                             size_t count,
                                             GPtrArray* snapshot_pins)
{
    GPtrArray* images = g_ptr_array_new_with_free_func(g_object_unref);
    GPtrArray* pinned_images = g_ptr_array_new();
    gum_process_enumerate_modules(peak_general_listener_collect_startup_module,
                                  images);
    for (guint i = 0; i < images->len; ++i) {
        GumModule* module = g_ptr_array_index(images, i);
        void* handle;
        if (dlopen_interceptor_pin_startup_target(
                GSIZE_TO_POINTER(gum_module_get_range(module)->base_address),
                gum_module_get_path(module), &handle)) {
            g_ptr_array_add(pinned_images, module);
            g_ptr_array_add(snapshot_pins, handle);
        }
    }
    peak_target_resolver_resolve_many_in_modules(resolutions, count,
                                                pinned_images);
    g_ptr_array_unref(pinned_images);
    g_ptr_array_unref(images);
}

static void
peak_general_listener_release_snapshot_pins(GPtrArray* snapshot_pins)
{
    for (guint i = 0; i < snapshot_pins->len; ++i) {
        dlopen_interceptor_finish_startup_pin(
            g_ptr_array_index(snapshot_pins, i), FALSE);
    }
    g_ptr_array_unref(snapshot_pins);
}
#endif

/* CUDA supports static runtime symbols and RTLD_LOCAL providers. */
__attribute__((visibility("hidden"))) gpointer
peak_general_listener_find_cuda_function(const char* symbol)
{
    gpointer address = peak_general_listener_find_function(symbol);
#ifdef PEAK_ATTACH_RUNTIME
    const char* owner_path = NULL;
    PeakTargetResolveRequest request = {
        .selector = symbol,
        .ordinary_first_match = TRUE,
    };
    GPtrArray* snapshot_pins = NULL;
    void* handle;
    if (address == NULL) {
        snapshot_pins = g_ptr_array_new();
        peak_general_listener_resolve_pinned_startup(&request, 1, snapshot_pins);
        if (request.result == PEAK_TARGET_RESOLVE_UNIQUE) {
            PeakTargetSymbolCandidate* candidate =
                g_ptr_array_index(request.resolution.candidates, 0);
            address = candidate->address;
            owner_path = candidate->module;
        }
    }
    if (address != NULL) {
        if (dlopen_interceptor_pin_startup_target(address, owner_path, &handle)) {
            const gboolean valid = owner_path != NULL ||
                peak_general_listener_find_function(symbol) == address;
            dlopen_interceptor_finish_startup_pin(handle, valid);
            if (!valid)
                address = NULL;
        } else {
            address = NULL;
        }
    }
    peak_target_resolution_clear(&request.resolution);
    if (snapshot_pins != NULL)
        peak_general_listener_release_snapshot_pins(snapshot_pins);
#endif
    return address;
}

void
peak_general_listener_attach()
{
    peak_general_listener_runtime_configure();
    peak_general_listener_init_reattach_policy();
    peak_general_controller_init_retry_limits();
    peak_general_controller_init_shutdown_policy();
    peak_general_controller_init_trace_config();
    peak_general_listener_init_attach_policy();
    peak_general_listener_final_heartbeat_overhead_seconds = 0.0;
    peak_general_listener_reset_final_report_snapshot();
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_valid,
        FALSE,
        memory_order_release);
    pthread_pause_enable();
    interceptor = gum_interceptor_obtain();
    array_listener = (GumInvocationListener**)g_new0(gpointer, peak_hook_address_count);
    array_listener_detached = g_new0(gboolean, peak_hook_address_count);
    array_listener_reattached = g_new0(gboolean, peak_hook_address_count);
    array_listener_revisited = g_new0(gboolean, peak_hook_address_count);
    array_listener_gum_detached = g_new0(gboolean, peak_hook_address_count);
    array_listener_gum_detach_flushed = g_new0(gboolean, peak_hook_address_count);
    peak_hook_last_detach_time = g_new0(double, peak_hook_address_count);
    peak_hook_states = g_new0(PeakHookState, peak_hook_address_count);
    if (!peak_hook_status_reserve(peak_hook_address_count)) {
        g_error("unable to reserve hook status cells");
    }
    peak_hook_status_reset_prefix(peak_hook_address_count);
    atomic_store_explicit(&peak_hook_status_published_count,
                          peak_hook_address_count,
                          memory_order_release);
    peak_hook_next_retry_time = g_new0(double, peak_hook_address_count);
    peak_hook_pending_observed_time = g_new0(double, peak_hook_address_count);
    peak_hook_pending_request_source =
        g_new0(PeakHookRequestSource, peak_hook_address_count);
    peak_hook_pending_request_calls = g_new0(gulong, peak_hook_address_count);
    peak_hook_pending_request_ratio = g_new0(double, peak_hook_address_count);
    peak_hook_pending_request_global_overhead =
        g_new0(double, peak_hook_address_count);
    peak_hook_pending_request_total_time =
        g_new0(double, peak_hook_address_count);
    peak_hook_pending_request_rate = g_new0(double, peak_hook_address_count);
    peak_hook_detach_profile_seconds =
        g_new0(double, peak_hook_address_count);
    peak_hook_reattach_request_calls =
        g_new0(gulong, peak_hook_address_count);
    peak_hook_reattach_request_calls_valid =
        g_new0(gboolean, peak_hook_address_count);
    peak_hook_cached_sample_calls = g_new0(gulong, peak_hook_address_count);
    peak_hook_cached_sample_profile_seconds =
        g_new0(double, peak_hook_address_count);
    peak_hook_cached_sample_valid =
        g_new0(gboolean, peak_hook_address_count);
    peak_hook_retry_count = g_new0(unsigned int, peak_hook_address_count);
    peak_hook_last_retry_status = g_new0(PeakDetachStatus, peak_hook_address_count);

    hook_address = g_new0(gpointer, peak_hook_address_count);
    peak_hook_provider_generation =
        g_new0(uint64_t, peak_hook_address_count);
    peak_demangled_strings = g_new0(char*, peak_hook_address_count);
    /*
     * Freeze the threshold before any target hook becomes executable.  The
     * callback reads this value without synchronization and publishes only the
     * exact crossing, so changing it after Gum activation would both race and
     * allow an early caller to step over the final threshold permanently.
     */
    peak_general_listener_configure_detach_threshold();
    gboolean startup_attach_can_skip_stop =
        peak_general_listener_startup_attach_can_skip_stop();
    /* Resolver bookkeeping is optional: pre-mutation allocation failure must
     * leave direct targets usable and skip only the C++ fallback. */
    gpointer* startup_direct = g_try_new0(gpointer, peak_hook_address_count);
    PeakTargetResolveRequest* startup_resolutions = g_try_new0(
        PeakTargetResolveRequest, peak_hook_address_count);
    gboolean startup_legacy_cxx_fallback =
        peak_env_truthy_general(g_getenv("PEAK_ENABLE_CXX_SYMBOL_SCAN"));
    gboolean startup_has_selector_resolution = FALSE;
#ifdef PEAK_ATTACH_RUNTIME
    /* A loader export lookup can miss local or non-exported symbols. */
    const gboolean startup_scan_direct_misses = TRUE;
    GPtrArray* snapshot_pins = g_ptr_array_new();
#else
    const gboolean startup_scan_direct_misses = startup_legacy_cxx_fallback;
#endif

    if (startup_direct == NULL || startup_resolutions == NULL) {
        g_free(startup_resolutions);
        g_free(startup_direct);
        startup_resolutions = NULL;
        startup_direct = NULL;
    }

    /* Preserve the loader's cheap exact lookup for ordinary C names.  The
     * resolver receives only explicit selectors and direct misses, then walks
     * modules/symbols once for the whole startup snapshot. */
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        gboolean explicit_selector =
            peak_symbol_should_use_cpp_map(peak_hook_strings[i]);

        if (!explicit_selector && startup_direct != NULL) {
            startup_direct[i] = peak_general_listener_find_function(peak_hook_strings[i]);
        }
        if (startup_resolutions != NULL &&
            (explicit_selector ||
             ((startup_direct == NULL || startup_direct[i] == NULL) &&
              startup_scan_direct_misses))) {
            startup_resolutions[i] = (PeakTargetResolveRequest){
                .selector = peak_hook_strings[i],
                .allow_legacy_short = startup_legacy_cxx_fallback,
#ifdef PEAK_ATTACH_RUNTIME
                .ordinary_first_match = !explicit_selector &&
                    !startup_legacy_cxx_fallback,
#endif
            };
            startup_has_selector_resolution = TRUE;
        }
    }
    if (startup_resolutions != NULL && startup_has_selector_resolution) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        atomic_fetch_add_explicit(
            &peak_general_listener_test_startup_selector_batch_count, 1,
            memory_order_relaxed);
#endif
#ifdef PEAK_ATTACH_RUNTIME
        peak_general_listener_resolve_pinned_startup(startup_resolutions,
                                                      peak_hook_address_count,
                                                      snapshot_pins);
#else
        peak_target_resolver_resolve_many(startup_resolutions,
                                          peak_hook_address_count);
#endif
    }
    PeakDetachRequest startup_requests[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    PeakGumTargetAttachPlan startup_plans[PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES];
    size_t startup_count = 0;
#ifdef PEAK_ATTACH_RUNTIME
    PeakDlopenStartupPin* startup_pins =
        g_new0(PeakDlopenStartupPin, peak_hook_address_count);
    PeakDlopenStartupPinCache startup_pin_cache = {0};
#endif
#if defined(GUM_PEAK_REDIRECT_RESOLVER_API_VERSION) && \
    defined(GUM_PEAK_MAX_PROLOGUE_SIZE)
    gboolean guarded_startup_batch = !startup_attach_can_skip_stop &&
        peak_detach_controller_strict_batch_supported();
#endif
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (startup_resolutions != NULL &&
            startup_resolutions[i].result == PEAK_TARGET_RESOLVE_UNIQUE) {
            const PeakTargetSymbolCandidate* candidate = g_ptr_array_index(
                startup_resolutions[i].resolution.candidates, 0);
            peak_memory_register_target_range(peak_hook_strings[i],
                                              candidate->symbol_address,
                                              candidate->size,
                                              candidate->module);
        }
        const PeakSupportTarget* support = peak_general_listener_support_target(
            peak_hook_strings[i],
            startup_resolutions != NULL ? &startup_resolutions[i] : NULL);
        if (support != NULL) {
            hook_address[i] = support->action == PEAK_SUPPORT_TARGET_WRAPPER
                ? peak_general_listener_find_function(support->wrapper) : NULL;
            if (support->action != PEAK_SUPPORT_TARGET_MAIN)
                peak_demangled_strings[i] = g_strdup(peak_hook_strings[i]);
            if (support->action == PEAK_SUPPORT_TARGET_DLOPEN)
                peak_log_info("[peak] skipping target dlopen: PEAK owns the dlopen listener used for dynamic attach\n");
        } else {
            gboolean explicit_selector =
                peak_symbol_should_use_cpp_map(peak_hook_strings[i]);
            gpointer ptr = startup_direct != NULL
                ? startup_direct[i]
                : peak_general_listener_find_function(peak_hook_strings[i]);
            if (ptr) {
                hook_address[i] = ptr;
                char* demangled = cxa_demangle(peak_hook_strings[i]);
                peak_demangled_strings[i] = g_strdup(demangled);
                free(demangled);
            } else {
                if (startup_resolutions != NULL &&
                    (explicit_selector || startup_scan_direct_misses)) {
                    gboolean terminal = FALSE;
                    hook_address[i] = peak_general_listener_use_selector_resolution(
                        peak_hook_strings[i], startup_resolutions[i].result,
                        &startup_resolutions[i].resolution,
                        &peak_demangled_strings[i], &terminal);
                    if (terminal) {
                        peak_demangled_strings[i] =
                            g_strdup(peak_hook_strings[i]);
                    }
                }
                if (hook_address[i] == NULL) {
                    if (peak_demangled_strings[i] == NULL) {
                        peak_startup_pending_target_count++;
                    }
                }
            }
        }
        if (hook_address[i]) {
            gpointer resolved_hook_address = hook_address[i];
#ifdef PEAK_ATTACH_RUNTIME
            PeakTargetResolveRequest* selector = startup_resolutions != NULL ?
                &startup_resolutions[i] : NULL;
            PeakTargetSymbolCandidate* candidate =
                selector != NULL && selector->result == PEAK_TARGET_RESOLVE_UNIQUE &&
                    selector->resolution.candidates != NULL ?
                g_ptr_array_index(selector->resolution.candidates, 0) : NULL;
            if (candidate != NULL && candidate->address != resolved_hook_address)
                candidate = NULL;
            const char* expected_path = candidate != NULL ? candidate->module : NULL;
            gboolean valid = dlopen_interceptor_pin_startup_target_cached(
                resolved_hook_address, expected_path, &startup_pins[i],
                &startup_pin_cache);
            if (valid && startup_pins[i].owner != NULL && candidate == NULL) {
                valid = peak_general_listener_find_function(
                    support != NULL ? support->wrapper : peak_hook_strings[i]) ==
                    resolved_hook_address;
            }
            if (!valid) {
                peak_log_debug("[peak] startup target owner unavailable for %s at %p\n",
                               peak_hook_strings[i], resolved_hook_address);
                if (startup_pin_cache.pin == &startup_pins[i]) {
                    g_clear_object(&startup_pin_cache.module);
                    startup_pin_cache = (PeakDlopenStartupPinCache){0};
                }
                dlopen_interceptor_finish_startup_pin(startup_pins[i].handle, FALSE);
                startup_pins[i].handle = NULL;
                startup_pins[i].owner = NULL;
                hook_address[i] = NULL;
                g_clear_pointer(&peak_demangled_strings[i], g_free);
                peak_startup_pending_target_count++;
                continue;
            }
#endif
            PeakGumTargetAttachPlan attach_plan;
            gboolean use_batch = FALSE;
#if defined(GUM_PEAK_REDIRECT_RESOLVER_API_VERSION) && \
    defined(GUM_PEAK_MAX_PROLOGUE_SIZE)
            use_batch = guarded_startup_batch &&
                peak_general_listener_initial_attach_can_batch(
                    resolved_hook_address, &attach_plan, startup_requests,
                    startup_count);
#endif
            if (!use_batch && startup_count) {
                peak_general_listener_initial_attach_batch(
                    startup_requests, startup_plans, startup_count,
                    startup_attach_can_skip_stop);
                startup_count = 0;
            }
            gboolean duplicate_address = FALSE;
            for (size_t j = 0; j < i; j++) {
                if (hook_address[j] == resolved_hook_address &&
                    array_listener[j] != NULL) {
                    duplicate_address = TRUE;
                    break;
                }
            }
            if (duplicate_address) {
                hook_address[i] = NULL;
                if (peak_demangled_strings[i] == NULL) {
                    peak_demangled_strings[i] =
                        g_strdup(peak_hook_strings[i]);
                }
                peak_log_debug("[peak] skipping duplicate startup target %s at %p\n",
                               peak_hook_strings[i],
                               resolved_hook_address);
                continue;
            }
            if (!peak_general_listener_attach_target_is_supported(
                    peak_hook_strings[i],
                    resolved_hook_address)) {
                hook_address[i] = NULL;
                g_free(peak_demangled_strings[i]);
                peak_demangled_strings[i] = NULL;
                continue;
            }
            GumInvocationListener* new_listener = g_object_new(PEAKGENERAL_TYPE_LISTENER, NULL);
            PEAKGENERAL_LISTENER(new_listener)->hook_id = i;
            hook_address[i] = NULL;
            if (!peak_general_listener_is_ready(
                    PEAKGENERAL_LISTENER(new_listener))) {
                g_printerr("[peak] skipping initial Gum attach for hook %lu (%s): unable to allocate listener statistics: %s\n",
                           (unsigned long)i,
                           peak_hook_strings[i] != NULL
                               ? peak_hook_strings[i]
                               : "<unknown>",
                           g_strerror(PEAKGENERAL_LISTENER(new_listener)
                                          ->fast_stats_errno));
                peak_general_listener_free(
                    PEAKGENERAL_LISTENER(new_listener));
                g_object_unref(new_listener);
                g_free(peak_demangled_strings[i]);
                peak_demangled_strings[i] = NULL;
                continue;
            }
            PeakDetachRequest mutation_request = {
                .hook_id = i,
                .symbol_name = peak_hook_strings[i],
                .function_address = resolved_hook_address,
                .interceptor = interceptor,
                .listener = new_listener,
                .operation = PEAK_DETACH_OPERATION_ATTACH,
            };
            if (!use_batch) {
                peak_general_listener_initial_attach_one(
                    mutation_request, startup_attach_can_skip_stop);
                continue;
            }
#if defined(GUM_PEAK_MAX_PROLOGUE_SIZE)
            mutation_request.blocked_pc_start = resolved_hook_address;
            mutation_request.blocked_pc_size = GUM_PEAK_MAX_PROLOGUE_SIZE;
#endif
            mutation_request.attach_options = &startup_plans[startup_count].options;
            startup_requests[startup_count] = mutation_request;
            startup_plans[startup_count++] = attach_plan;
            if (startup_count == PEAK_GENERAL_CONTROLLER_MAX_BATCH_CANDIDATES) {
                peak_general_listener_initial_attach_batch(
                    startup_requests, startup_plans, startup_count,
                    startup_attach_can_skip_stop);
                startup_count = 0;
            }
        }
    }
    peak_general_listener_initial_attach_batch(
        startup_requests, startup_plans, startup_count,
        startup_attach_can_skip_stop);
#ifdef PEAK_ATTACH_RUNTIME
    g_clear_object(&startup_pin_cache.module);
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (startup_pins[i].owner != NULL && array_listener[i] != NULL)
            startup_pins[i].owner->installed = TRUE;
    }
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        dlopen_interceptor_finish_startup_pin(startup_pins[i].handle,
                                              startup_pins[i].installed);
    }
    g_free(startup_pins);
    peak_general_listener_release_snapshot_pins(snapshot_pins);
#endif
    for (size_t i = 0; startup_resolutions != NULL &&
                       i < peak_hook_address_count; i++) {
        peak_target_resolution_clear(&startup_resolutions[i].resolution);
    }
    g_free(startup_resolutions);
    g_free(startup_direct);
}

#ifdef PEAK_HAVE_FORK_PROFILE
/* Freeze publication and patch transactions together. Callback counters
 * remain live in the parent and are never imported into the child's report. */
bool peak_general_listener_prepare_fork(void)
{
    /* An internal helper can be forked by the caller draining requests
     * while it already owns the listener lock. */
    if (thread_data.fast_ignore_level != 0)
        return false;
    pthread_mutex_lock(&lock);
    return true;
}

void peak_general_listener_parent_after_fork(void)
{
    pthread_mutex_unlock(&lock);
}

bool peak_general_listener_after_fork(double parent_elapsed)
{
    lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    general_controller_wake_mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    detach_trace_mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    heartbeat_mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    heartbeat_cond = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    general_controller_thread_started = general_controller_running = FALSE;
    atomic_store(&general_controller_owner_known, FALSE);
    atomic_store(&general_controller_wake_sequence, 0);
    atomic_store(&peak_general_listener_dropped_calls, 0);
    atomic_store(&peak_general_listener_dropped_threads, 0);
    general_controller_thread = (pthread_t)0;
    peak_general_controller_batch_cursor = 0;
    peak_general_controller_next_batch_id = 1;
    fork_start_time = peak_main_time;
    fork_budget_debit = enable_global_heartbeat
        ? peak_fork_budget_reserve(fork_budget_debit + last_heartbeat_cost,
                                   parent_elapsed, global_target_ratio, heartbeat_time / 1e6)
        : 0.0;
    last_heartbeat_cost = 0.0;
    bool detached = false;
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        PeakGeneralListener* listener = (PeakGeneralListener*)array_listener[i];
        if (listener == NULL)
            continue;
        /* The anonymous private mapping can be reset without copying its
         * pages in the child. Fall back to resetting each field in place. */
        if (listener->fast_active != NULL &&
            madvise(listener->fast_active, listener->fast_stats_mapping_size, MADV_DONTNEED) != 0) {
            for (size_t slot = 0; slot < listener->fast_stats_capacity; slot++) {
                atomic_store_explicit(
                    peak_general_listener_fast_active_slot(listener, slot),
                    0, memory_order_relaxed);
                __atomic_store_n(
                    peak_general_listener_num_calls_slot(listener, slot),
                    0, __ATOMIC_RELAXED);
                peak_general_listener_reset_timing(listener, slot);
            }
        }
        if (listener->checkpoint_shadow != NULL &&
            madvise(listener->checkpoint_shadow, listener->checkpoint_shadow_mapping_size, MADV_DONTNEED) != 0)
            memset(listener->checkpoint_shadow, 0, listener->checkpoint_shadow_mapping_size);
        atomic_store_explicit(&listener->calls_seen, 0, memory_order_relaxed);
        atomic_store_explicit(&listener->fast_lifetime_abandoners, 0, memory_order_relaxed);
        listener->retired_num_calls = listener->retired_thread_count = 0;
        listener->retired_timed_thread_count = 0;
        listener->retired_timing_partial = FALSE;
        listener->retired_total_time = listener->retired_exclusive_time = 0;
        listener->retired_max_total_time = listener->retired_min_total_time = 0;
        listener->retired_max_time = listener->retired_min_time = 0;
        array_listener_detached[i] = array_listener_reattached[i] = array_listener_revisited[i] = FALSE;
        peak_hook_last_detach_time[i] = peak_hook_detach_profile_seconds[i] = 0;
        peak_hook_cached_sample_valid[i] = peak_hook_reattach_request_calls_valid[i] = FALSE;
        peak_general_controller_reset_retry_unlocked(i);
        PeakHookState state = peak_hook_states[i];
        if (state == PEAK_HOOK_DETACH_REQUESTED) state = PEAK_HOOK_ATTACHED;
        if (state == PEAK_HOOK_REATTACH_REQUESTED) state = PEAK_HOOK_DETACHED;
        peak_general_controller_set_state_unlocked(i, state);
        if (state == PEAK_HOOK_DETACHED) {
            detached |= peak_general_listener_request_reattach_unlocked(i);
        }
    }
    /* Only this stack survives fork. Preserve its return trampoline leases
     * but exclude intervals that started in a different process. */
    if (thread_data.initialized) {
        thread_data.self_mapped_valid = pthread_listener_current_thread_slot(&thread_data.self_mapped_id);
        thread_data.dropped_thread_noted = FALSE;
        for (gulong i = 0; i < thread_data.level; i++) {
            PeakGeneralInvocationEntry* entry = &thread_data.entries[i];
            if (entry->fast_dispatch && thread_data.self_mapped_valid) {
                peak_general_listener_fast_active_add(entry->listener, thread_data.self_mapped_id);
                entry->start_ns = 0;
            }
        }
    }
    return detached;
}

void peak_general_listener_child_trace(void)
{
    if (peak_controller_trace_enabled)
        peak_controller_trace_path = g_strdup_printf("%s.%ld", g_getenv("PEAK_DETACH_TRACE_PATH"), (long)getpid());
}
#endif

/* Checkpoint and report snapshot capture. */
#ifdef PEAK_ENABLE_TEST_HOOKS
PEAK_API int
peak_general_listener_test_detach_count_latch_state_gate(void)
{
    PeakGeneralListener listener = {0};
    gulong saved_detach_count = peak_detach_count;
    unsigned long long initial_unresolved;
    unsigned long long initial_snapshot;
    unsigned long long stale_attached;
    unsigned long long current_attached;
    int result = 0;

    atomic_init(&listener.callback_hook_control, PEAK_HOOK_UNRESOLVED);
    peak_detach_count = 7;

    /*
     * Callback-first initial activation: the crossing bit must be converted
     * into a request by the first ATTACHED state publication.
     */
    if (peak_general_listener_try_publish_detach_count_request(&listener, 7) ||
        (atomic_load_explicit(&listener.callback_hook_control,
                              memory_order_acquire) &
         PEAK_CALLBACK_INITIAL_DETACH_COUNT_CROSSING_BIT) == 0 ||
        !peak_general_listener_publish_callback_hook_state(
            &listener,
            PEAK_HOOK_ATTACHED) ||
        !peak_general_listener_take_detach_count_request(&listener)) {
        result = 1;
        goto out;
    }

    /*
     * State-writer-first initial activation: a stale UNRESOLVED CAS must fail
     * and expose the new ATTACHED snapshot for the callback's one retry.
     */
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_UNRESOLVED);
    initial_snapshot =
        atomic_load_explicit(&listener.callback_hook_control,
                             memory_order_acquire);
    initial_unresolved = initial_snapshot;
    if (peak_general_listener_publish_callback_hook_state(
            &listener,
            PEAK_HOOK_ATTACHED) ||
        peak_general_listener_try_publish_initial_detach_count_crossing_snapshot(
            &listener,
            &initial_snapshot) ||
        !peak_general_listener_first_attached_generation_is_adjacent(
            initial_unresolved,
            initial_snapshot) ||
        !peak_general_listener_try_publish_detach_count_request_snapshot(
            &listener,
            initial_snapshot) ||
        !peak_general_listener_take_detach_count_request(&listener)) {
        result = 2;
        goto out;
    }

    /*
     * A callback paused in UNRESOLVED must not treat an ATTACHED state from a
     * later detach/reattach generation as the adjacent first publication.
     */
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_UNRESOLVED);
    initial_unresolved =
        atomic_load_explicit(&listener.callback_hook_control,
                             memory_order_acquire);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_ATTACHED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACH_REQUESTED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACHING);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACHED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_REATTACH_REQUESTED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_REATTACHING);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_ATTACHED);
    initial_snapshot = initial_unresolved;
    if (peak_general_listener_try_publish_initial_detach_count_crossing_snapshot(
            &listener,
            &initial_snapshot) ||
        peak_general_listener_first_attached_generation_is_adjacent(
            initial_unresolved,
            initial_snapshot) ||
        (atomic_load_explicit(&listener.callback_hook_control,
                              memory_order_acquire) &
         PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) != 0) {
        result = 3;
        goto out;
    }

    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACHING);
    if (peak_general_listener_try_publish_detach_count_request(&listener, 7) ||
        (atomic_load_explicit(&listener.callback_hook_control,
                              memory_order_acquire) &
         PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) != 0) {
        result = 4;
        goto out;
    }

    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_ATTACHED);
    if (peak_general_listener_try_publish_detach_count_request(&listener, 6) ||
        !peak_general_listener_try_publish_detach_count_request(&listener, 7) ||
        (atomic_load_explicit(&listener.callback_hook_control,
                              memory_order_acquire) &
         PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) == 0 ||
        !peak_general_listener_take_detach_count_request(&listener) ||
        (atomic_load_explicit(&listener.callback_hook_control,
                              memory_order_acquire) &
         PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) != 0) {
        result = 5;
        goto out;
    }

    /*
     * Deterministically model a callback paused after loading generation A.
     * A complete detach/reattach lifecycle must make that stale snapshot
     * unable to publish against generation B's ATTACHED state.
     */
    stale_attached =
        atomic_load_explicit(&listener.callback_hook_control,
                             memory_order_acquire);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACH_REQUESTED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACHING);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_DETACHED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_REATTACH_REQUESTED);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_REATTACHING);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_ATTACHED);
    current_attached =
        atomic_load_explicit(&listener.callback_hook_control,
                             memory_order_acquire);
    if ((stale_attached & ~PEAK_CALLBACK_HOOK_CONTROL_LOW_MASK) ==
            (current_attached & ~PEAK_CALLBACK_HOOK_CONTROL_LOW_MASK) ||
        peak_general_listener_try_publish_detach_count_request_snapshot(
            &listener,
            stale_attached) ||
        (atomic_load_explicit(&listener.callback_hook_control,
                              memory_order_acquire) &
         PEAK_CALLBACK_DETACH_COUNT_REQUEST_BIT) != 0) {
        result = 6;
        goto out;
    }

    if (!peak_general_listener_try_publish_detach_count_request(&listener, 7) ||
        !peak_general_listener_take_detach_count_request(&listener)) {
        result = 7;
        goto out;
    }

    if (!peak_general_listener_try_publish_detach_count_request(&listener, 7)) {
        result = 8;
        goto out;
    }
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_REATTACHING);
    peak_general_listener_publish_callback_hook_state(
        &listener,
        PEAK_HOOK_ATTACHED);
    if (peak_general_listener_take_detach_count_request(&listener)) {
        result = 9;
    }

out:
    peak_detach_count = saved_detach_count;
    return result;
}

PEAK_API int
peak_general_listener_test_checkpoint_snapshot_lock_hold(void)
{
    return pthread_mutex_lock(&lock);
}

PEAK_API int
peak_general_listener_test_checkpoint_snapshot_lock_release(void)
{
    return pthread_mutex_unlock(&lock);
}
#endif

static gboolean
peak_general_listener_checkpoint_snapshot_lock(void)
{
    return pthread_mutex_trylock(&lock) == 0;
}

typedef struct {
    PeakGeneralListenerCheckpointShadow* shadows;
    gulong* sequences;
    int* invalid;
} PeakExecCheckpointThreadSnapshot;

#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_checkpoint_test_busy_pause = 0;
static _Atomic int peak_checkpoint_test_busy_held = 0;
static _Atomic int peak_checkpoint_test_busy_released = 0;

PEAK_API void
peak_general_listener_test_checkpoint_busy_pause_enable(void)
{
    atomic_store_explicit(&peak_checkpoint_test_busy_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_checkpoint_test_busy_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_checkpoint_test_busy_pause,
                          1,
                          memory_order_release);
}

PEAK_API int
peak_general_listener_test_checkpoint_busy_is_held(void)
{
    return atomic_load_explicit(&peak_checkpoint_test_busy_held,
                                memory_order_acquire);
}

PEAK_API void
peak_general_listener_test_checkpoint_busy_release(void)
{
    atomic_store_explicit(&peak_checkpoint_test_busy_released,
                          1,
                          memory_order_release);
}

static void
peak_general_listener_test_checkpoint_busy_pause(void)
{
    if (atomic_load_explicit(&peak_checkpoint_test_busy_pause,
                             memory_order_acquire) == 0) {
        return;
    }
    atomic_store_explicit(&peak_checkpoint_test_busy_held,
                          1,
                          memory_order_release);
    while (atomic_load_explicit(&peak_checkpoint_test_busy_released,
                                memory_order_acquire) == 0) {
        sched_yield();
    }
    atomic_store_explicit(&peak_checkpoint_test_busy_pause,
                          0,
                          memory_order_release);
}
#endif

static gboolean
peak_exec_checkpoint_copy_listener(
    const PeakGeneralListener* listener,
    PeakExecCheckpointThreadSnapshot* snapshot,
    size_t thread_count)
{
#if defined(__linux__) && defined(SYS_process_vm_readv)
    if (listener->checkpoint_shadow == NULL ||
        thread_count > listener->fast_stats_capacity) {
        errno = EOPNOTSUPP;
        return FALSE;
    }
    struct iovec local = { snapshot->shadows,
                           thread_count * sizeof(*snapshot->shadows) };
    struct iovec remote = { listener->checkpoint_shadow,
                            thread_count * sizeof(*listener->checkpoint_shadow) };
    size_t expected = thread_count * sizeof(*snapshot->shadows);
    for (unsigned int attempt = 0; attempt < 8; attempt++) {
        gboolean busy = FALSE;

        for (size_t index = 0; index < thread_count; index++) {
            snapshot->sequences[index] = atomic_load_explicit(
                &listener->checkpoint_shadow[index].sequence, memory_order_acquire);
            snapshot->invalid[index] = atomic_load_explicit(
                &listener->checkpoint_shadow[index].invalid, memory_order_acquire);
            if ((snapshot->sequences[index] & 1UL) != 0 ||
                snapshot->invalid[index] != 0) {
                busy = TRUE;
                break;
            }
        }
        if (busy) {
#ifdef PEAK_ENABLE_TEST_HOOKS
            peak_general_listener_test_checkpoint_busy_pause();
#endif
            continue;
        }

        long copied = peak_exec_raw_syscall6(
            SYS_process_vm_readv,
            (long)getpid(),
            (long)&local,
            1,
            (long)&remote,
            1,
            0);
        if (copied < 0 || (size_t)copied != expected) {
            return FALSE;
        }
        for (size_t index = 0; index < thread_count; index++) {
            gulong current = atomic_load_explicit(
                &listener->checkpoint_shadow[index].sequence, memory_order_acquire);
            int invalid = atomic_load_explicit(
                &listener->checkpoint_shadow[index].invalid, memory_order_acquire);
            if (current != snapshot->sequences[index] ||
                invalid != snapshot->invalid[index] || invalid != 0 ||
                (current & 1UL) != 0) {
                busy = TRUE;
                break;
            }
        }
        if (!busy) {
            return TRUE;
        }
    }
    errno = EAGAIN;
    return FALSE;
#else
    (void)listener;
    (void)snapshot;
    (void)thread_count;
    errno = ENOSYS;
    return FALSE;
#endif
}

static void
peak_exec_checkpoint_free_snapshot(PeakExecCheckpointRow* records,
                                   size_t* name_lengths,
                                   char* names,
                                   void* thread_storage)
{
    free(thread_storage);
    free(names);
    free(name_lengths);
    free(records);
}

gboolean
peak_general_listener_checkpoint_for_exec(unsigned long long checkpoint_index)
{
    size_t hook_count;
    size_t thread_count;
    size_t name_bytes = 0;
    size_t thread_storage_bytes;
    PeakExecCheckpointRow* records = NULL;
    size_t* name_lengths = NULL;
    char* names = NULL;
    void* thread_storage = NULL;
    PeakExecCheckpointThreadSnapshot threads = {0};
    if (!peak_general_listener_checkpoint_snapshot_lock()) {
        return FALSE;
    }
    hook_count = peak_hook_address_count;
    thread_count = peak_max_num_threads;
    pthread_mutex_unlock(&lock);

    if (hook_count > SIZE_MAX / sizeof(*records) ||
        hook_count > SIZE_MAX / sizeof(*name_lengths) ||
        thread_count > SIZE_MAX / sizeof(gdouble)) {
        errno = EOVERFLOW;
        return FALSE;
    }
    records = calloc(hook_count != 0 ? hook_count : 1, sizeof(*records));
    name_lengths = calloc(hook_count != 0 ? hook_count : 1,
                          sizeof(*name_lengths));
    if (records == NULL || name_lengths == NULL) {
        peak_exec_checkpoint_free_snapshot(records,
                                           name_lengths,
                                           NULL,
                                           NULL);
        return FALSE;
    }

    if (!peak_general_listener_checkpoint_snapshot_lock()) {
        peak_exec_checkpoint_free_snapshot(records,
                                           name_lengths,
                                           NULL,
                                           NULL);
        return FALSE;
    }
    for (size_t i = 0; i < hook_count; i++) {
        const char* name =
            (peak_demangled_strings != NULL &&
             peak_demangled_strings[i] != NULL) ?
                peak_demangled_strings[i] :
            (peak_hook_strings != NULL && peak_hook_strings[i] != NULL) ?
                peak_hook_strings[i] :
                "";
        size_t length = strlen(name) + 1;

        if (length > SIZE_MAX - name_bytes) {
            pthread_mutex_unlock(&lock);
            peak_exec_checkpoint_free_snapshot(records,
                                               name_lengths,
                                               NULL,
                                               NULL);
            errno = EOVERFLOW;
            return FALSE;
        }
        name_lengths[i] = length;
        name_bytes += length;
    }
    pthread_mutex_unlock(&lock);

    if (thread_count != 0 &&
        thread_count > SIZE_MAX /
            (sizeof(PeakGeneralListenerCheckpointShadow) + sizeof(gulong) +
             sizeof(int))) {
        peak_exec_checkpoint_free_snapshot(records,
                                           name_lengths,
                                           NULL,
                                           NULL);
        errno = EOVERFLOW;
        return FALSE;
    }
    thread_storage_bytes = thread_count *
        (sizeof(PeakGeneralListenerCheckpointShadow) + sizeof(gulong) +
         sizeof(int));
    names = malloc(name_bytes != 0 ? name_bytes : 1);
    int thread_storage_error = posix_memalign(
        &thread_storage,
        64,
        thread_storage_bytes != 0 ? thread_storage_bytes : 1);
    if (thread_storage_error != 0) {
        thread_storage = NULL;
        peak_exec_checkpoint_free_snapshot(records,
                                           name_lengths,
                                           names,
                                           thread_storage);
        errno = thread_storage_error;
        return FALSE;
    }
    if (names == NULL) {
        peak_exec_checkpoint_free_snapshot(records,
                                           name_lengths,
                                           names,
                                           thread_storage);
        return FALSE;
    }
    threads.shadows = thread_storage;
    threads.sequences = (gulong*)(threads.shadows + thread_count);
    threads.invalid = (int*)(threads.sequences + thread_count);

    if (!peak_general_listener_checkpoint_snapshot_lock()) {
        peak_exec_checkpoint_free_snapshot(records,
                                           name_lengths,
                                           names,
                                           thread_storage);
        return FALSE;
    }
    size_t name_offset = 0;
    for (size_t i = 0; i < hook_count; i++) {
        const char* name;
        char* record_name;
        size_t current_length;

        if (i >= peak_hook_address_count || hook_address == NULL ||
            array_listener == NULL || hook_address[i] == NULL ||
            array_listener[i] == NULL) {
            continue;
        }
        name =
            (peak_demangled_strings != NULL &&
             peak_demangled_strings[i] != NULL) ?
                peak_demangled_strings[i] :
            (peak_hook_strings != NULL && peak_hook_strings[i] != NULL) ?
                peak_hook_strings[i] :
                "";
        current_length = strlen(name) + 1;
        PeakGeneralListener* checkpoint_listener =
            PEAKGENERAL_LISTENER(array_listener[i]);
        /* Join-retired threads no longer own an active shadow slot.  The
         * global controller lock excludes retirement while this snapshot is
         * assembled; the retired mutex preserves the same ordering for
         * report/checkpoint readers. */
        g_mutex_lock(&checkpoint_listener->retired_mutex);
        records[i].num_calls = checkpoint_listener->retired_num_calls;
        records[i].total_time = checkpoint_listener->retired_total_time;
        records[i].exclusive_time = checkpoint_listener->retired_exclusive_time;
        records[i].threads_seen = checkpoint_listener->retired_thread_count;
        records[i].max_total_time = checkpoint_listener->retired_max_total_time;
        records[i].min_total_time = checkpoint_listener->retired_min_total_time;
        records[i].max_time = checkpoint_listener->retired_max_time;
        records[i].min_time = checkpoint_listener->retired_min_time;
        g_mutex_unlock(&checkpoint_listener->retired_mutex);
        if (current_length > name_lengths[i] ||
            !peak_exec_checkpoint_copy_listener(
                checkpoint_listener,
                &threads,
                thread_count)) {
            pthread_mutex_unlock(&lock);
            peak_exec_checkpoint_free_snapshot(records,
                                               name_lengths,
                                               names,
                                               thread_storage);
            return FALSE;
        }
        record_name = names + name_offset;
        memcpy(record_name, name, current_length);
        records[i].name = record_name;
        name_offset += name_lengths[i];

        for (size_t j = 0; j < thread_count; j++) {
            const PeakGeneralListenerCheckpointShadow* shadow =
                &threads.shadows[j];
            gulong calls = shadow->completed_calls;

            records[i].num_calls += calls;
            records[i].total_time += shadow->total_time;
            records[i].exclusive_time += shadow->exclusive_time;
            if (calls != 0) {
                records[i].threads_seen++;
                if (shadow->total_time > records[i].max_total_time) {
                    records[i].max_total_time = shadow->total_time;
                }
                if (shadow->total_time < records[i].min_total_time ||
                    records[i].threads_seen == 1) {
                    records[i].min_total_time = shadow->total_time;
                }
                if (shadow->max_time > records[i].max_time) {
                    records[i].max_time = shadow->max_time;
                }
                if (shadow->min_time < records[i].min_time ||
                    records[i].threads_seen == 1) {
                    records[i].min_time = shadow->min_time;
                }
            }
        }
    }
    pthread_mutex_unlock(&lock);

    gboolean written = peak_exec_checkpoint_write_rows(
        checkpoint_index,
        records,
        hook_count,
        peak_general_overhead);
    peak_exec_checkpoint_free_snapshot(records,
                                       name_lengths,
                                       names,
                                       thread_storage);
    return written;
}

static PeakReportSnapshot*
peak_general_listener_build_report_snapshot(
    const gulong* sum_num_calls,
    const gdouble* sum_total_time,
    const gdouble* max_total_time,
    const gdouble* min_total_time,
    const gdouble* sum_exclusive_time,
    const gfloat* sum_max_time,
    const gfloat* sum_min_time,
    const gulong* thread_count,
    int rank_count,
    const PeakReportOverhead* report_overhead)
{
    PeakReportSnapshot* snapshot =
        peak_report_snapshot_create(peak_hook_address_count);

    if (snapshot == NULL) {
        return NULL;
    }
    get_argv0(&snapshot->program);
    snapshot->overhead_per_call = peak_general_overhead;
    snapshot->dropped_calls = atomic_load_explicit(
        &peak_general_listener_dropped_calls, memory_order_relaxed);
    snapshot->dropped_threads = atomic_load_explicit(
        &peak_general_listener_dropped_threads, memory_order_relaxed);
#ifdef PEAK_HAVE_FORK_PROFILE
    if (fork_start_time == 0)
#endif
        peak_jit_provider_get_diagnostics(&snapshot->jit);
    snapshot->rank_count = rank_count;
    if (report_overhead != NULL) {
        snapshot->overhead = *report_overhead;
    }

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        const char* name =
            peak_demangled_strings != NULL &&
                    peak_demangled_strings[i] != NULL ?
                peak_demangled_strings[i] :
            peak_hook_strings != NULL && peak_hook_strings[i] != NULL ?
                peak_hook_strings[i] :
                "";

        if (!peak_report_snapshot_set_name(snapshot, i, name)) {
            peak_report_snapshot_destroy(snapshot);
            return NULL;
        }
        snapshot->instrumented[i] = hook_address[i] != NULL;
        snapshot->detached[i] = array_listener_detached != NULL ?
                                    array_listener_detached[i] : FALSE;
        snapshot->reattached[i] = array_listener_reattached != NULL ?
                                      array_listener_reattached[i] : FALSE;
        snapshot->revisited[i] = array_listener_revisited != NULL ?
                                     array_listener_revisited[i] : FALSE;
        snapshot->num_calls[i] = sum_num_calls[i];
        snapshot->total_time[i] = sum_total_time[i];
        snapshot->max_total_time[i] = max_total_time[i];
        snapshot->min_total_time[i] = min_total_time[i];
        snapshot->exclusive_time[i] = sum_exclusive_time[i];
        snapshot->max_time[i] = sum_max_time[i];
        snapshot->min_time[i] = sum_min_time[i];
        snapshot->thread_count[i] = thread_count[i];
    }
    return snapshot;
}

static void
peak_general_listener_release_report_names(void)
{
    if (peak_demangled_strings == NULL) {
        return;
    }
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        g_free(peak_demangled_strings[i]);
    }
    g_free(peak_demangled_strings);
    peak_demangled_strings = NULL;
}

static double
peak_general_listener_profile_seconds_from_calls(gulong* sum_num_calls)
{
    double profile_seconds = 0.0;

    if (sum_num_calls == NULL) {
        return 0.0;
    }

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (hook_address[i] && sum_num_calls[i] != 0) {
            profile_seconds +=
                (double)sum_num_calls[i] * peak_general_overhead;
        }
    }
    double heartbeat_profile_seconds =
        peak_general_listener_report_heartbeat_overhead_seconds();
    if (peak_general_listener_positive_finite(heartbeat_profile_seconds) &&
        profile_seconds <= DBL_MAX - heartbeat_profile_seconds) {
        profile_seconds += heartbeat_profile_seconds;
    }

    return profile_seconds;
}

static void
peak_general_listener_populate_report_risk_fields(PeakReportOverhead* report)
{
    double profile_control_risk_seconds = DBL_MAX;

    if (report == NULL) {
        return;
    }
    report->local_ranks = peak_general_listener_local_mpi_ranks();
    report->control_risk_seconds =
        peak_general_listener_control_risk_seconds(report->control_seconds);
    (void)peak_general_listener_add_nonnegative_finite(
        report->profile_seconds,
        report->control_risk_seconds,
        &profile_control_risk_seconds);
    report->profile_control_risk_seconds = profile_control_risk_seconds;
}

static PeakReportOverhead
peak_general_listener_local_report_overhead(gulong* sum_num_calls)
{
    PeakReportOverhead overhead = {0};
    PeakDetachAccountingSnapshot accounting;
    double elapsed_seconds = peak_main_time;
    double control_risk_seconds = 0.0;
    double profile_control_risk_seconds = DBL_MAX;

    if (peak_general_listener_final_report_snapshot.valid) {
        overhead = (PeakReportOverhead) {
            .valid = TRUE,
            .accounting_valid =
                peak_general_listener_final_report_snapshot.accounting_valid,
            .local_ranks =
                peak_general_listener_final_report_snapshot.local_ranks,
            .stop_window_count =
                peak_general_listener_final_report_snapshot.stop_window_count,
            .failed_stop_window_count =
                peak_general_listener_final_report_snapshot.failed_stop_window_count,
            .elapsed_seconds =
                peak_general_listener_final_report_snapshot.elapsed_seconds,
            .elapsed_min_seconds =
                peak_general_listener_final_report_snapshot.elapsed_seconds,
            .elapsed_max_seconds =
                peak_general_listener_final_report_snapshot.elapsed_seconds,
            .profile_seconds =
                peak_general_listener_final_report_snapshot.profile_seconds,
            .control_seconds =
                peak_general_listener_final_report_snapshot.control_seconds,
            .management_seconds =
                peak_general_listener_final_report_snapshot.management_seconds,
            .control_risk_seconds =
                peak_general_listener_final_report_snapshot.control_risk_seconds,
            .profile_control_risk_seconds =
                peak_general_listener_final_report_snapshot.profile_control_risk_seconds,
            .profile_ratio =
                peak_general_listener_final_report_snapshot.profile_ratio,
            .control_ratio =
                peak_general_listener_final_report_snapshot.control_ratio,
            .profile_control_risk_ratio =
                peak_general_listener_final_report_snapshot.profile_control_risk_ratio,
            .control_risk_ratio =
                peak_general_listener_final_report_snapshot.control_risk_ratio,
            .ratio = peak_general_listener_final_report_snapshot.ratio,
            .management_ratio =
                peak_general_listener_final_report_snapshot.management_ratio,
        };
        return overhead;
    }

    overhead.profile_seconds =
        peak_general_listener_profile_seconds_from_calls(sum_num_calls);
    overhead.accounting_valid =
        peak_general_listener_runtime_accounting_snapshot(&accounting);
    overhead.stop_window_count =
        peak_general_listener_control_window_count_since_heartbeat(
            &accounting);
    overhead.failed_stop_window_count =
        peak_general_listener_failed_window_count_since_heartbeat(
            &accounting);
    overhead.elapsed_seconds = elapsed_seconds;
    overhead.elapsed_min_seconds = elapsed_seconds;
    overhead.elapsed_max_seconds = elapsed_seconds;
    overhead.control_seconds =
        (double)peak_general_listener_control_wall_ns_since_heartbeat(
            &accounting) / 1e9;
    overhead.management_seconds =
        peak_general_listener_management_cpu_seconds();
    control_risk_seconds =
        peak_general_listener_control_risk_seconds(overhead.control_seconds);
    (void)peak_general_listener_add_nonnegative_finite(
        overhead.profile_seconds,
        control_risk_seconds,
        &profile_control_risk_seconds);
    if (elapsed_seconds > 0.0) {
        overhead.profile_ratio =
            overhead.profile_seconds / elapsed_seconds;
        overhead.control_ratio =
            overhead.control_seconds / elapsed_seconds;
        overhead.profile_control_risk_ratio =
            profile_control_risk_seconds / elapsed_seconds;
        overhead.control_risk_ratio =
            control_risk_seconds / elapsed_seconds;
        overhead.ratio =
            (overhead.profile_seconds + overhead.control_seconds) /
            elapsed_seconds;
        overhead.management_ratio =
            overhead.management_seconds / elapsed_seconds;
    }
    overhead.valid = TRUE;
    peak_general_listener_populate_report_risk_fields(&overhead);
    return overhead;
}

/* Final reporting and shutdown. */
static void
peak_general_listener_refresh_revisited_markers(
    const gulong* local_final_calls)
{
    if (array_listener_revisited == NULL) {
        return;
    }

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (!array_listener_revisited[i] &&
            local_final_calls != NULL &&
            array_listener_reattached != NULL &&
            array_listener_reattached[i] &&
            peak_hook_reattach_request_calls != NULL &&
            peak_hook_reattach_request_calls_valid != NULL &&
            peak_hook_reattach_request_calls_valid[i] &&
            local_final_calls[i] > peak_hook_reattach_request_calls[i]) {
            array_listener_revisited[i] = TRUE;
        }
    }
}

#ifdef HAVE_MPI
typedef struct {
    gboolean* previous_detached;
    gboolean* previous_reattached;
    gboolean* previous_revisited;
    gboolean* installed_detached;
    gboolean* installed_reattached;
    gboolean* installed_revisited;
} PeakReportMarkerSwap;
#endif

static PeakReportFormatOptions
peak_general_listener_report_format_options(
    gboolean active_rank_local_mpi_output)
{
    long world_size = -1;
    gboolean multi_rank_mpi_output =
        active_rank_local_mpi_output &&
        peak_general_listener_mpi_env_rank_size(NULL, &world_size) &&
        world_size > 1;
    const PeakReportFormatOptions options = {
        .print_text = peak_general_listener_should_print_text(
            multi_rank_mpi_output),
        .truncate_names = peak_truncate_function_name,
    };

    return options;
}

static void
peak_general_listener_report_uninstrumented_selectors(void)
{
    gchar* examples[4] = { NULL };
    size_t count = 0;

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        gchar* selector = peak_hook_strings[i];

        if ((hook_address[i] != NULL && array_listener[i] != NULL) ||
            !peak_symbol_should_use_cpp_map(selector)) {
            continue;
        }
        if (count < G_N_ELEMENTS(examples) - 1) {
            examples[count] = selector;
        }
        count++;
        peak_log_info("[peak] no hook for selector '%s' in the process writing this report\n",
                      selector);
    }
    if (count > 0) {
        gchar* sample = g_strjoinv(", ", examples);

        peak_log_warn("[peak] %zu explicit symbol selector%s had no installed hook in the process writing this report: %s%s. Use PEAK_VERBOSITY=info for details\n",
                      count, count == 1 ? "" : "s", sample,
                      count < G_N_ELEMENTS(examples) ? "" : ", …");
        g_free(sample);
    }
}

static gboolean
peak_general_listener_write_report(PeakReportSnapshot* snapshot,
                                   gboolean sanitize,
                                   gboolean rank_local,
                                   gboolean host_disambiguate_rank_local)
{
    PeakReportFormatOptions options;
    gboolean csv_succeeded;
    gboolean text_succeeded;

    if (snapshot == NULL) {
        return FALSE;
    }
    if (sanitize) {
        peak_report_snapshot_prepare_for_render(snapshot);
    }
    options = peak_general_listener_report_format_options(
        rank_local && host_disambiguate_rank_local);
    if (rank_local) {
        csv_succeeded = host_disambiguate_rank_local ?
            peak_report_formatter_write_rank_local_csv_host_disambiguated(
                snapshot) :
            peak_report_formatter_write_rank_local_csv(snapshot);
    } else {
        csv_succeeded = peak_report_formatter_write_csv(snapshot);
    }
    text_succeeded = peak_report_formatter_write_text(snapshot, &options);
    if (options.print_text) {
        peak_general_listener_report_uninstrumented_selectors();
    }
    peak_general_listener_release_report_names();
    return csv_succeeded && text_succeeded;
}

#ifdef HAVE_MPI
static PeakReportMarkerSwap
peak_general_listener_begin_report_marker_swap(
    const PeakReportSnapshot* source)
{
    PeakReportMarkerSwap swap = {
        .previous_detached = array_listener_detached,
        .previous_reattached = array_listener_reattached,
        .previous_revisited = array_listener_revisited,
        .installed_detached =
            g_new0(gboolean, peak_hook_address_count),
        .installed_reattached =
            g_new0(gboolean, peak_hook_address_count),
        .installed_revisited =
            g_new0(gboolean, peak_hook_address_count),
    };

    if (source != NULL) {
        for (size_t i = 0; i < peak_hook_address_count; i++) {
            swap.installed_detached[i] = source->detached[i] != 0;
            swap.installed_reattached[i] = source->reattached[i] != 0;
            swap.installed_revisited[i] = source->revisited[i] != 0;
        }
    }
    array_listener_detached = swap.installed_detached;
    array_listener_reattached = swap.installed_reattached;
    array_listener_revisited = swap.installed_revisited;
    return swap;
}

static void
peak_general_listener_commit_report_marker_swap(
    PeakReportMarkerSwap* swap)
{
    if (swap == NULL) {
        return;
    }
    g_free(swap->previous_detached);
    g_free(swap->previous_reattached);
    g_free(swap->previous_revisited);
    memset(swap, 0, sizeof(*swap));
}

static void
peak_general_listener_rollback_report_marker_swap(
    PeakReportMarkerSwap* swap)
{
    if (swap == NULL) {
        return;
    }
    array_listener_detached = swap->previous_detached;
    array_listener_reattached = swap->previous_reattached;
    array_listener_revisited = swap->previous_revisited;
    g_free(swap->installed_detached);
    g_free(swap->installed_reattached);
    g_free(swap->installed_revisited);
    memset(swap, 0, sizeof(*swap));
}
#endif

#ifdef HAVE_MPI
static gboolean
peak_general_listener_run_socket_report(
    PeakReportSnapshot* local,
    PeakSocketReportRankSource rank_source)
{
    PeakSocketReportSession* session = NULL;
    PeakReportSnapshot* aggregate = NULL;
    PeakSocketReportStatus status = peak_socket_report_transport_begin(
        local, rank_source, &session, &aggregate);

    if (status == PEAK_SOCKET_REPORT_SINGLE_READY) {
        gboolean write_succeeded =
            peak_general_listener_write_report(
                aggregate, TRUE, FALSE, FALSE);

        peak_report_snapshot_destroy(aggregate);
        return write_succeeded;
    }
    if (status == PEAK_SOCKET_REPORT_PEER_RELEASED) {
        return TRUE;
    }
    if (status != PEAK_SOCKET_REPORT_ROOT_PREPARED ||
        session == NULL || aggregate == NULL) {
        peak_socket_report_transport_abort(session);
        peak_report_snapshot_destroy(aggregate);
        return FALSE;
    }

    PeakReportMarkerSwap marker_swap =
        peak_general_listener_begin_report_marker_swap(aggregate);
    PeakReportFormatOptions options =
        peak_general_listener_report_format_options(FALSE);

    if (!peak_report_formatter_write_csv(aggregate)) {
        peak_socket_report_transport_abort(session);
        peak_general_listener_rollback_report_marker_swap(&marker_swap);
        peak_report_snapshot_destroy(aggregate);
        return FALSE;
    }
    if (!peak_report_formatter_write_text(aggregate, &options)) {
        peak_socket_report_transport_abort(session);
        peak_general_listener_rollback_report_marker_swap(&marker_swap);
        peak_report_snapshot_destroy(aggregate);
        return FALSE;
    }
    if (!peak_socket_report_transport_commit(session)) {
        /*
         * The aggregate CSV is complete and atomically published. Preserve it
         * even when some peers missed the release; those peers may also emit
         * rank-local fallbacks, but deleting the valid aggregate would lose
         * the only complete report.
         */
        peak_general_listener_rollback_report_marker_swap(&marker_swap);
        peak_report_snapshot_destroy(aggregate);
        return FALSE;
    }
    peak_general_listener_release_report_names();
    peak_general_listener_commit_report_marker_swap(&marker_swap);
    peak_report_snapshot_destroy(aggregate);
    return TRUE;
}
#endif

gboolean
peak_general_listener_mpi_reducer_failed_closed(void)
{
#ifdef HAVE_MPI
    return peak_mpi_report_transport_failed_closed();
#else
    return FALSE;
#endif
}

static uint32_t
peak_general_listener_output_capability(
    PeakOutputAggregationMode aggregation_mode)
{
    if (aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI) {
        return PEAK_CAPABILITY_MPI_REPORT;
    }
    if (aggregation_mode == PEAK_OUTPUT_AGGREGATION_SOCKET) {
        return PEAK_CAPABILITY_SOCKET_REPORT;
    }
    return PEAK_CAPABILITY_LOCAL_REPORT;
}

static uint32_t
peak_general_listener_requested_output_capability(
    const PeakReportSnapshot* snapshot,
    PeakOutputAggregationMode attempted_mode)
{
    uint32_t requested = snapshot != NULL
        ? snapshot->capabilities.requested &
            PEAK_CAPABILITY_REPORT_TRANSPORTS
        : peak_report_capability_manifest().requested &
            PEAK_CAPABILITY_REPORT_TRANSPORTS;

    return requested != 0
        ? requested
        : peak_general_listener_output_capability(attempted_mode);
}

static void
peak_general_listener_project_output_outcome(
    PeakReportSnapshot* snapshot,
    PeakOutputAggregationMode attempted_mode,
    PeakOutputAggregationMode actual_mode)
{
    peak_report_capability_manifest_set_output_outcome(
        &snapshot->capabilities,
        peak_general_listener_requested_output_capability(
            snapshot, attempted_mode),
        peak_general_listener_output_capability(actual_mode));
}

static void
peak_general_listener_commit_output_outcome(
    const PeakReportSnapshot* snapshot,
    PeakOutputAggregationMode attempted_mode,
    PeakOutputAggregationMode actual_mode)
{
    peak_report_capability_set_output_outcome(
        peak_general_listener_requested_output_capability(
            snapshot, attempted_mode),
        peak_general_listener_output_capability(actual_mode));
}

gboolean
peak_general_listener_print_with_mpi_job_policy(
    PeakOutputAggregationMode aggregation_mode,
    gboolean active_mpi_job,
    gboolean* report_write_succeeded)
{
    gboolean used_mpi_aggregation = FALSE;
    gboolean write_succeeded = FALSE;
    gboolean report_capture_ready;
    gboolean skip_report_output = FALSE;
    gboolean timing_partial = FALSE;
    PeakReportSnapshot* local_snapshot = NULL;

    if (report_write_succeeded != NULL) {
        *report_write_succeeded = FALSE;
    }

#ifdef HAVE_MPI
    peak_mpi_report_transport_reset_failed_closed();
#endif
    if (interceptor != NULL) {
        peak_general_listener_fast_ignore_current_thread();
        gum_interceptor_ignore_current_thread(interceptor);
    }

    gulong* sum_num_calls = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*sum_num_calls));
    gdouble* sum_total_time = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*sum_total_time));
    gdouble* max_total_time = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*max_total_time));
    gdouble* min_total_time = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*min_total_time));
    gdouble* sum_exclusive_time = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*sum_exclusive_time));
    gfloat* sum_max_time = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*sum_max_time));
    gfloat* sum_min_time = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*sum_min_time));
    gulong* thread_count = peak_general_listener_try_report_array(
        peak_hook_address_count, sizeof(*thread_count));

    report_capture_ready = !(peak_hook_address_count != 0 &&
        (sum_num_calls == NULL || sum_total_time == NULL ||
         max_total_time == NULL || min_total_time == NULL ||
         sum_exclusive_time == NULL || sum_max_time == NULL ||
         sum_min_time == NULL || thread_count == NULL));
    if (!report_capture_ready) {
        /* Nothing has been detached or otherwise mutated for report capture. */
#ifdef HAVE_MPI
        if (aggregation_mode != PEAK_OUTPUT_AGGREGATION_MPI)
#endif
        peak_report_snapshot_note_degraded(PEAK_PROFILER_DEGRADED_REPORT,
                                           "final report allocation failed");
    }
    for (size_t i = 0; report_capture_ready && i < peak_hook_address_count; i++) {
        if (hook_address[i]) {
            PeakGeneralListener* pg_listener =
                PEAKGENERAL_LISTENER(array_listener[i]);
            /* Retired logical threads are deliberately not represented by a
             * reusable active slot.  Fold their exit-only snapshot in first
             * so active-slot minima/maxima remain semantically distinct. */
            g_mutex_lock(&pg_listener->retired_mutex);
            sum_num_calls[i] = pg_listener->retired_num_calls;
            sum_total_time[i] = pg_listener->retired_total_time;
            sum_exclusive_time[i] = pg_listener->retired_exclusive_time;
            max_total_time[i] = pg_listener->retired_max_total_time;
            min_total_time[i] = pg_listener->retired_min_total_time;
            sum_max_time[i] = pg_listener->retired_max_time;
            sum_min_time[i] = pg_listener->retired_min_time;
            thread_count[i] = pg_listener->retired_thread_count;
            gulong timed_threads = pg_listener->retired_timed_thread_count;
            timing_partial |= pg_listener->retired_timing_partial;
            for (size_t j = 0; j < pg_listener->fast_stats_capacity; j++) {
                _Atomic gulong* timed =
                    peak_general_listener_timed_calls_slot(pg_listener, j);
                gulong completed = atomic_load_explicit(timed, memory_order_acquire);
                gulong calls = peak_general_listener_num_calls_load(
                    peak_general_listener_num_calls_slot(pg_listener, j));
                sum_num_calls[i] += calls;
                if (calls == 0)
                    continue;
                thread_count[i]++;
                gdouble total_time, exclusive_time;
                gfloat max_time, min_time;
                /* One return may already have passed the suspension check.
                 * If it publishes during capture, reread once. Never wait
                 * for a worker interrupted inside a target or callback. */
                for (unsigned attempt = 0; ; attempt++) {
                    max_time = atomic_load_explicit(
                        peak_general_listener_max_time_slot(pg_listener, j),
                        memory_order_relaxed);
                    min_time = atomic_load_explicit(
                        peak_general_listener_min_time_slot(pg_listener, j),
                        memory_order_relaxed);
                    exclusive_time = atomic_load_explicit(
                        peak_general_listener_exclusive_time_slot(pg_listener, j),
                        memory_order_relaxed);
                    total_time = atomic_load_explicit(
                        peak_general_listener_total_time_slot(pg_listener, j),
                        memory_order_relaxed);
                    if (completed == calls || attempt != 0)
                        break;
                    gulong latest = atomic_load_explicit(timed, memory_order_acquire);
                    if (latest == completed)
                        break;
                    completed = latest;
                }
                timing_partial |= calls != completed;
                if (completed == 0)
                    continue;

                timed_threads++;
                sum_total_time[i] += total_time;
                sum_exclusive_time[i] += exclusive_time;
                if (total_time > max_total_time[i]) {
                    max_total_time[i] = total_time;
                }
                if (total_time < min_total_time[i] ||
                    timed_threads == 1) {
                    min_total_time[i] = total_time;
                }
                if (max_time > sum_max_time[i]) {
                    sum_max_time[i] = max_time;
                }
                if (min_time < sum_min_time[i] ||
                    timed_threads == 1) {
                    sum_min_time[i] = min_time;
                }
            }
            g_mutex_unlock(&pg_listener->retired_mutex);
            if (thread_count[i] == 0) {
                min_total_time[i] = DBL_MAX;
                sum_min_time[i] = FLT_MAX;
            } else if (timed_threads == 0) {
                min_total_time[i] = 0.0;
                sum_min_time[i] = 0.0f;
            }
        }
    }
    if (report_capture_ready) {
        peak_general_listener_refresh_revisited_markers(sum_num_calls);
    }

    if (report_capture_ready) {
        PeakReportOverhead local_report =
            peak_general_listener_local_report_overhead(sum_num_calls);
        peak_report_snapshot_set_transport_overhead(&local_report);
        local_snapshot = peak_general_listener_build_report_snapshot(
            sum_num_calls,
            sum_total_time,
            max_total_time,
            min_total_time,
            sum_exclusive_time,
            sum_max_time,
            sum_min_time,
            thread_count,
            1,
            &local_report);
        report_capture_ready = local_snapshot != NULL;
    }
    if (local_snapshot != NULL) {
        local_snapshot->degraded_mask |=
            peak_report_snapshot_degraded_mask();
        local_snapshot->capabilities =
            peak_report_capability_manifest();
#ifdef PEAK_HAVE_FORK_PROFILE
        if (fork_start_time > 0) {
            /* The build capabilities still describe this binary, but the
             * child starts only CPU control and writes a local report. */
            const uint32_t child_capabilities = PEAK_CAPABILITY_CPU_TARGET |
                PEAK_CAPABILITY_STRICT_MUTATION | PEAK_CAPABILITY_LOCAL_REPORT;
            PeakProfilerCapabilityManifest* manifest = &local_snapshot->capabilities;
            manifest->requested &= child_capabilities;
            manifest->active &= child_capabilities;
            manifest->partial &= child_capabilities;
            if (timing_partial)
                manifest->partial |= PEAK_CAPABILITY_CPU_TARGET;
            manifest->retained &= child_capabilities;
            manifest->failed &= child_capabilities;
            manifest->cuda_found_apis = 0;
            manifest->cuda_installed_apis = 0;
            manifest->cuda_failed_apis = 0;
            local_snapshot->degraded_mask &=
                ~(PEAK_PROFILER_DEGRADED_MEMORY_TRACKING |
                  PEAK_PROFILER_DEGRADED_CUDA | PEAK_PROFILER_DEGRADED_JIT |
                  PEAK_PROFILER_DEGRADED_DYNAMIC_DSO);
        }
#endif
    }

#ifdef HAVE_MPI
    if (aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI &&
        !peak_mpi_report_transport_preflight_report_ready(
            report_capture_ready)) {
        if (local_snapshot != NULL) {
            local_snapshot->degraded_mask |=
                peak_report_snapshot_degraded_mask();
            peak_general_listener_project_output_outcome(
                local_snapshot,
                aggregation_mode,
                PEAK_OUTPUT_AGGREGATION_LOCAL);
            peak_general_listener_commit_output_outcome(
                local_snapshot,
                aggregation_mode,
                PEAK_OUTPUT_AGGREGATION_LOCAL);
            write_succeeded = peak_general_listener_write_report(
                local_snapshot, TRUE, TRUE, active_mpi_job);
        } else {
            peak_report_capability_set_output_outcome(
                peak_general_listener_requested_output_capability(
                    NULL, aggregation_mode),
                0);
        }
        /* All ranks have completed the preflight agreement.  Do not enter a
         * payload collective after an allocation failure or a poisoned MPI
         * request, but retain any local report that was safely captured. */
        skip_report_output = TRUE;
    }
#endif
    if (local_snapshot != NULL && !skip_report_output) {
#ifdef HAVE_MPI
        if (aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI) {
            PeakReportSnapshot* aggregate = NULL;
            peak_general_listener_project_output_outcome(
                local_snapshot,
                aggregation_mode,
                PEAK_OUTPUT_AGGREGATION_MPI);
            PeakMpiReportTransportResult result =
                peak_mpi_report_transport_reduce(local_snapshot, &aggregate);

            /* The reducer can discover an allocation/transport failure after
             * this rank captured its snapshot.  Local fallback must carry the
             * latest process-wide degradation metadata, not a stale copy. */
            local_snapshot->degraded_mask |=
                peak_report_snapshot_degraded_mask();

            if (result == PEAK_MPI_REPORT_TRANSPORT_ROOT_READY) {
                PeakReportMarkerSwap marker_swap =
                    peak_general_listener_begin_report_marker_swap(aggregate);

                peak_general_listener_commit_report_marker_swap(&marker_swap);
                write_succeeded =
                    peak_general_listener_write_report(
                        aggregate, TRUE, FALSE, FALSE);
                peak_report_snapshot_destroy(aggregate);
                peak_general_listener_commit_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_MPI);
                used_mpi_aggregation = TRUE;
            } else if (result == PEAK_MPI_REPORT_TRANSPORT_PEER_COMPLETE) {
                PeakReportMarkerSwap marker_swap =
                    peak_general_listener_begin_report_marker_swap(NULL);

                peak_general_listener_commit_report_marker_swap(&marker_swap);
                write_succeeded = TRUE;
                peak_general_listener_commit_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_MPI);
                used_mpi_aggregation = TRUE;
            } else if (result == PEAK_MPI_REPORT_TRANSPORT_FAILED_CLOSED &&
                       peak_general_listener_socket_reduce_fallback_enabled()) {
                g_printerr("[peak] MPI reducer failed; trying PEAK-owned socket aggregation fallback without further MPI calls\n");
                peak_general_listener_project_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_SOCKET);
                write_succeeded = peak_general_listener_run_socket_report(
                    local_snapshot,
                    active_mpi_job ?
                        PEAK_SOCKET_REPORT_RANK_ENV_REQUIRED :
                        PEAK_SOCKET_REPORT_RANK_ENV_ONLY);
                if (write_succeeded) {
                    peak_general_listener_commit_output_outcome(
                        local_snapshot,
                        aggregation_mode,
                        PEAK_OUTPUT_AGGREGATION_SOCKET);
                } else {
                    g_printerr("[peak] MPI reducer socket fallback failed; writing rank-local output\n");
                    peak_general_listener_project_output_outcome(
                        local_snapshot,
                        aggregation_mode,
                        PEAK_OUTPUT_AGGREGATION_LOCAL);
                    peak_general_listener_commit_output_outcome(
                        local_snapshot,
                        aggregation_mode,
                        PEAK_OUTPUT_AGGREGATION_LOCAL);
                    write_succeeded = peak_general_listener_write_report(
                        local_snapshot, TRUE, TRUE, active_mpi_job);
                }
            } else {
                peak_general_listener_project_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_LOCAL);
                peak_general_listener_commit_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_LOCAL);
                write_succeeded = peak_general_listener_write_report(
                    local_snapshot, TRUE, TRUE, active_mpi_job);
            }
        } else if (aggregation_mode == PEAK_OUTPUT_AGGREGATION_SOCKET) {
            peak_general_listener_project_output_outcome(
                local_snapshot,
                aggregation_mode,
                PEAK_OUTPUT_AGGREGATION_SOCKET);
            write_succeeded = peak_general_listener_run_socket_report(
                local_snapshot,
                active_mpi_job ?
                    PEAK_SOCKET_REPORT_RANK_ENV_REQUIRED :
                    PEAK_SOCKET_REPORT_RANK_MPI_OR_ENV);
            if (write_succeeded) {
                peak_general_listener_commit_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_SOCKET);
            } else if (
                peak_general_listener_socket_reduce_fallback_enabled()) {
                g_printerr("[peak] Socket aggregation failed; falling back to rank-local output\n");
                peak_general_listener_project_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_LOCAL);
                peak_general_listener_commit_output_outcome(
                    local_snapshot,
                    aggregation_mode,
                    PEAK_OUTPUT_AGGREGATION_LOCAL);
                write_succeeded = peak_general_listener_write_report(
                    local_snapshot, TRUE, TRUE, active_mpi_job);
            } else {
                peak_report_capability_set_output_outcome(
                    peak_general_listener_requested_output_capability(
                        local_snapshot, aggregation_mode),
                    0);
            }
        } else {
            peak_general_listener_project_output_outcome(
                local_snapshot,
                aggregation_mode,
                PEAK_OUTPUT_AGGREGATION_LOCAL);
            peak_general_listener_commit_output_outcome(
                local_snapshot,
                aggregation_mode,
                PEAK_OUTPUT_AGGREGATION_LOCAL);
            write_succeeded = peak_general_listener_write_report(
                local_snapshot, TRUE, TRUE, active_mpi_job);
        }
#else
        peak_general_listener_project_output_outcome(
            local_snapshot,
            aggregation_mode,
            PEAK_OUTPUT_AGGREGATION_LOCAL);
        peak_general_listener_commit_output_outcome(
            local_snapshot,
            aggregation_mode,
            PEAK_OUTPUT_AGGREGATION_LOCAL);
        write_succeeded = peak_general_listener_write_report(
            local_snapshot, TRUE, TRUE, active_mpi_job);
#endif
    } else if (local_snapshot == NULL) {
        /* Report capture owns no listener mutation and may be abandoned. */
#ifdef HAVE_MPI
        if (aggregation_mode != PEAK_OUTPUT_AGGREGATION_MPI)
#endif
        peak_report_snapshot_note_degraded(PEAK_PROFILER_DEGRADED_REPORT,
                                           "final report snapshot allocation failed");
        peak_report_capability_set_output_outcome(
            peak_general_listener_requested_output_capability(
                NULL, aggregation_mode),
            0);
    }

    peak_report_snapshot_destroy(local_snapshot);
    g_free(sum_num_calls);
    g_free(sum_total_time);
    g_free(max_total_time);
    g_free(min_total_time);
    g_free(sum_exclusive_time);
    g_free(sum_max_time);
    g_free(sum_min_time);
    g_free(thread_count);

    if (interceptor != NULL) {
        gum_interceptor_unignore_current_thread(interceptor);
        peak_general_listener_fast_unignore_current_thread();
    }
    if (report_write_succeeded != NULL) {
        *report_write_succeeded = write_succeeded;
    }
    return used_mpi_aggregation;
}

gboolean
peak_general_listener_print(PeakOutputAggregationMode aggregation_mode,
                            gboolean* report_write_succeeded)
{
    return peak_general_listener_print_with_mpi_job_policy(
        aggregation_mode,
        FALSE,
        report_write_succeeded);
}

#ifdef PEAK_HAVE_FORK_PROFILE
void
peak_general_listener_print_fork_child(void)
{
    (void)peak_general_listener_print_with_mpi_job_policy(
        PEAK_OUTPUT_AGGREGATION_LOCAL, FALSE, NULL);
}
#endif

gboolean peak_general_listener_dettach()
{
    if (interceptor == NULL) {
        return TRUE;
    }

    peak_general_listener_controller_stop();
    if (gum_interceptor_peak_unwind_reconcile_current_thread()) {
        peak_general_listener_reap_known_unwound();
    }

#if defined(__APPLE__) || defined(PEAK_ATTACH_RUNTIME)
    /*
     * A process destructor cannot prove that arbitrary application threads
     * have stopped.  Keep every Gum target context and listener reachable and
     * let process exit reclaim them instead of performing an unguarded final
     * detach/free sequence.
     */
    peak_log_info("[peak] Resident process-exit teardown leaves Gum target listener state alive\n");
    return FALSE;
#endif

    pthread_t controller_tid = pthread_self();
    pthread_t* tid_keys = g_new0(pthread_t, peak_max_num_threads);
    size_t* mapped_ids = g_new0(size_t, peak_max_num_threads);
    int* pause_session_ids = g_new0(int, peak_max_num_threads);
    int* pause_status = g_new0(int, peak_max_num_threads);

    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (hook_address[i]) {
            gboolean shutdown_ok = FALSE;
            unsigned int shutdown_attempts = 0;
            PeakGeneralShutdownFailure shutdown_failure = {
                .bucket = PEAK_GENERAL_SHUTDOWN_FAILURE_NONE,
                .status = PEAK_DETACH_STATUS_ERROR
            };
            double deadline = peak_second() +
                              ((double)peak_general_controller_shutdown_drain_ms() /
                               1000.0);

            do {
                gboolean snapshot_complete = FALSE;
                size_t snapshot_count =
                    pthread_listener_snapshot_threads(tid_keys,
                                                      mapped_ids,
                                                      peak_max_num_threads,
                                                      &snapshot_complete);
                for (size_t s = 0; s < snapshot_count; s++) {
                    pause_session_ids[s] = -1;
                    pause_status[s] = -1;
                }

                shutdown_attempts++;
                shutdown_ok = peak_general_controller_shutdown_hook_unlocked(
                    i,
                    controller_tid,
                    tid_keys,
                    mapped_ids,
                    pause_session_ids,
                    pause_status,
                    snapshot_count,
                    snapshot_complete,
                    &shutdown_failure);
                if (shutdown_ok) {
                    break;
                }
                if (peak_second() >= deadline) {
                    break;
                }
                usleep(1000);
            } while (TRUE);

            if (!shutdown_ok) {
                pthread_mutex_unlock(&lock);
                g_free(pause_status);
                g_free(pause_session_ids);
                g_free(mapped_ids);
                g_free(tid_keys);
                g_printerr("[peak] Gum shutdown detach was not proven safe; bucket=%s status=%s attempts=%u; leaving listener state alive\n",
                           peak_general_shutdown_failure_bucket_string(
                               &shutdown_failure),
                           peak_detach_controller_status_string(
                               shutdown_failure.status),
                           shutdown_attempts);
                return FALSE;
            }
        }
    }
    pthread_mutex_unlock(&lock);

    PeakDetachStatus helper_shutdown_status = PEAK_DETACH_STATUS_ERROR;
    if (!peak_detach_controller_shutdown_helper(&helper_shutdown_status)) {
        g_free(pause_status);
        g_free(pause_session_ids);
        g_free(mapped_ids);
        g_free(tid_keys);
        g_printerr("[peak] detach helper shutdown failed: %s; leaving listener state alive\n",
                   peak_detach_controller_status_string(helper_shutdown_status));
        return FALSE;
    }

    g_free(pause_status);
    g_free(pause_session_ids);
    g_free(mapped_ids);
    g_free(tid_keys);

    if (!peak_general_controller_flush_teardown()) {
        g_printerr("[peak] Gum detach teardown did not flush; leaving listener state alive\n");
        return FALSE;
    }

    atomic_store_explicit(&peak_hook_status_published_count,
                          0,
                          memory_order_release);

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (hook_address[i] && array_listener[i] != NULL) {
            peak_general_listener_free(PEAKGENERAL_LISTENER(array_listener[i]));
            g_object_unref(array_listener[i]);
        }
    }
    g_object_unref(interceptor);
    g_free(hook_address);
    g_free(peak_hook_provider_generation);
    g_free(array_listener_detached);
    g_free(array_listener_reattached);
    g_free(array_listener_revisited);
    g_free(array_listener_gum_detached);
    g_free(array_listener_gum_detach_flushed);
    g_free(peak_hook_last_detach_time);
    g_free(peak_hook_states);
    g_free(peak_hook_next_retry_time);
    g_free(peak_hook_pending_observed_time);
    g_free(peak_hook_pending_request_source);
    g_free(peak_hook_pending_request_calls);
    g_free(peak_hook_pending_request_ratio);
    g_free(peak_hook_pending_request_global_overhead);
    g_free(peak_hook_pending_request_total_time);
    g_free(peak_hook_pending_request_rate);
    g_free(peak_hook_detach_profile_seconds);
    g_free(peak_hook_reattach_request_calls);
    g_free(peak_hook_reattach_request_calls_valid);
    g_free(peak_hook_cached_sample_calls);
    g_free(peak_hook_cached_sample_profile_seconds);
    g_free(peak_hook_cached_sample_valid);
    g_free(peak_hook_retry_count);
    g_free(peak_hook_last_retry_status);
    g_free(array_listener);

    interceptor = NULL;
    hook_address = NULL;
    peak_hook_provider_generation = NULL;
    array_listener_detached = NULL;
    array_listener_reattached = NULL;
    array_listener_revisited = NULL;
    array_listener_gum_detached = NULL;
    array_listener_gum_detach_flushed = NULL;
    peak_hook_last_detach_time = NULL;
    peak_hook_states = NULL;
    peak_hook_next_retry_time = NULL;
    peak_hook_pending_observed_time = NULL;
    atomic_store_explicit(&peak_general_listener_runtime_start_ns,
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&peak_general_listener_heartbeat_control_baseline_ns,
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_count,
        0,
        memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_failed_count,
        0,
        memory_order_relaxed);
    atomic_store_explicit(
        &peak_general_listener_heartbeat_control_baseline_valid,
        FALSE,
        memory_order_release);
    peak_hook_pending_request_source = NULL;
    peak_hook_pending_request_calls = NULL;
    peak_hook_pending_request_ratio = NULL;
    peak_hook_pending_request_global_overhead = NULL;
    peak_hook_pending_request_total_time = NULL;
    peak_hook_pending_request_rate = NULL;
    peak_hook_detach_profile_seconds = NULL;
    peak_hook_reattach_request_calls = NULL;
    peak_hook_reattach_request_calls_valid = NULL;
    peak_hook_cached_sample_calls = NULL;
    peak_hook_cached_sample_profile_seconds = NULL;
    peak_hook_cached_sample_valid = NULL;
    peak_hook_retry_count = NULL;
    peak_hook_last_retry_status = NULL;
    array_listener = NULL;

    return TRUE;
}
