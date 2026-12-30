#define _GNU_SOURCE
#include <errno.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef HAVE_MPI
#include <mpi.h>
#include "internal/mpi_teardown_guard.h"
#include "internal/mpi_active_clock.h"
#include "mpi_interceptor.h"
#endif

#ifdef HAVE_CUDA
#include "cuda_interceptor.h"
#endif

#include "general_listener.h"
#include "internal/general_listener/fork_profile.h"
#ifdef PEAK_HAVE_FORK_PROFILE
#include "internal/exec_raw_syscall.h"
#include <fcntl.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#include "detach_controller.h"
#include "exec_interceptor.h"
#include "internal/exec_interceptor_internal.h"
#ifdef PEAK_ATTACH_RUNTIME
#include "internal/attach_runtime_config.h"
#include "internal/filesystem_stat_guard.h"
#endif
#include "internal/general_listener_internal.h"
#if defined(__APPLE__) || defined(PEAK_ATTACH_RUNTIME)
#include "internal/general_listener/attach_policy.h"
#endif
#if defined(__APPLE__) && defined(PEAK_HAVE_GUM_DARWIN_PATCH_API)
#include "internal/gum_peak_darwin_patch_api.h"
#endif
#include "internal/general_listener/report_snapshot.h"
#include "internal/general_listener/runtime_config.h"
#include "internal/general_listener/output_identity.h"
#include "internal/jit_provider.h"
#include "internal/target_resolver.h"
#include "logging.h"
#include "pthread_listener.h"
#include "dlopen_interceptor.h"
#include "malloc_interceptor.h"
#include "utils/env_parser.h"
#include "utils/mpi_utils.h"
#include "utils/target_config.h"
#include "utils/utils.h"

#define PEAK_TARGET_ENV                        "PEAK_TARGET"
#define PEAK_TARGET_FILE_ENV                   "PEAK_TARGET_FILE"
#define PEAK_TARGET_GROUP_ENV                  "PEAK_TARGET_GROUP"
#define PEAK_GPU_TARGET_ENV                    "PEAK_GPU_TARGET"
#define PEAK_GPU_TARGET_FILE_ENV               "PEAK_GPU_TARGET_FILE"
#define PEAK_GPU_MONITOR_ALL                   "PEAK_GPU_MONITOR_ALL"
#define PEAK_NAME_TRUNCATE                     "PEAK_NAME_TRUNCATE"
#define PEAK_TARGET_DELIM                     ','
#define PEAK_ENABLE_PER_TARGET_HEARTBEAT_ENV   "PEAK_ENABLE_PER_TARGET_HEARTBEAT"
#define PEAK_ENABLE_GLOBAL_HEARTBEAT_ENV       "PEAK_ENABLE_GLOBAL_HEARTBEAT"
#define PEAK_ENABLE_REATTACH_ENV               "PEAK_ENABLE_REATTACH"
#define PEAK_MAX_NUM_THREADS_ENV               "PEAK_MAX_NUM_THREADS"
/* Each target owns a 64-byte hot slot (plus optional checkpoint storage).
 * Keep the process-wide knob bounded so large target groups cannot turn an
 * accidental environment value into multi-gigabyte listener mappings. */
#define PEAK_MAX_NUM_THREADS_LIMIT             4096UL
#define PEAK_MEMORY_PROFILE                    "PEAK_MEMORY_PROFILE"
#define PEAK_MEMORY_TRACK_ALL                  "PEAK_MEMORY_TRACK_ALL"
#define PEAK_OUTPUT_AGGREGATION_ENV            "PEAK_OUTPUT_AGGREGATION"
#define PEAK_MPI_COLLECTIVE_OUTPUT_ENV         "PEAK_MPI_COLLECTIVE_OUTPUT"
#define PEAK_MPI_ACTIVATION_POLICY_ENV          "PEAK_MPI_ACTIVATION_POLICY"
#define PEAK_MPI_REAL_FINALIZE_ENV             "PEAK_MPI_REAL_FINALIZE"
#define PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS_ENV \
    "PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS"
#define PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS_DEFAULT 5000U
#undef g_printerr
#define g_printerr(...) peak_log_warn(__VA_ARGS__)


gboolean* peak_need_detach;
gboolean* peak_detached;
gdouble* heartbeat_overhead;
PeakHeartbeatArgs* args;
extern _Atomic gboolean heartbeat_running;
pthread_t heartbeat_thread;
static _Atomic int peak_heartbeat_started = 0;
PEAK_API size_t peak_hook_address_count;
unsigned int heartbeat_time;
unsigned int check_interval;
unsigned long long sig_stop_ack_wait_interval;
unsigned long long sig_cont_wait_interval;
float target_profile_ratio;
float global_target_ratio;
float peak_global_reattach_factor;
float peak_global_detach_factor;
bool enable_per_target_heartbeat;
bool enable_global_heartbeat;
bool enable_reattach;
unsigned int hb_min_us;
unsigned int hb_max_us;
double hb_k_err;
double hb_k_rate;
double hb_ema_a;
size_t peak_gpu_hook_address_count;
char** peak_hook_strings;
char** peak_gpu_hook_strings;
gulong peak_max_num_threads;
double peak_main_time;
float peak_detach_cost;
gboolean peak_gpu_monitor_all = false;
gboolean peak_truncate_function_name = false;
gboolean peak_memory_profile = false;
gboolean peak_memory_track_all = false;
typedef struct {
    gboolean cpu;
    gboolean gpu;
    gboolean memory;
    gboolean jit;
} PeakRequestedWork;
static PeakRequestedWork peak_requested_work;
static PeakOutputAggregationMode peak_requested_output_aggregation =
    PEAK_OUTPUT_AGGREGATION_LOCAL;
#ifdef HAVE_MPI
static int found_MPI;
#endif

static _Atomic uint64_t peak_exit_status = 0;
#define PEAK_EXIT_STATUS_VALID (UINT64_C(1) << 63)
static _Atomic int peak_runtime_active = 0;
static _Atomic pid_t peak_runtime_owner_pid = 0;
static PeakEnvWarningState peak_max_num_threads_warning_emitted;
typedef enum {
    PEAK_RUNTIME_ACTIVATION_NOT_READY = 0,
    PEAK_RUNTIME_ACTIVATION_READY = 1,
    PEAK_RUNTIME_ACTIVATION_IN_PROGRESS = 2,
    PEAK_RUNTIME_ACTIVATION_ACTIVE = 3,
    PEAK_RUNTIME_ACTIVATION_CANCELED = 4,
    PEAK_RUNTIME_ACTIVATION_REJECTED = 5,
    PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT = 6,
} PeakRuntimeActivationState;
static _Atomic int peak_runtime_activation_state =
    PEAK_RUNTIME_ACTIVATION_NOT_READY;
static _Atomic int peak_deferred_activation_warning_emitted = 0;
static pthread_t peak_runtime_activation_owner;
static _Atomic int peak_runtime_activation_owner_known = 0;
static pthread_mutex_t peak_runtime_activation_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t peak_runtime_activation_cond;
static pthread_once_t peak_runtime_activation_cond_once = PTHREAD_ONCE_INIT;
static _Atomic int peak_runtime_activation_cond_ready;
static _Atomic int peak_runtime_activation_wait_warning_emitted;
static PeakEnvWarningState peak_runtime_activation_timeout_warning_emitted;
static unsigned int peak_runtime_activation_wait_timeout_ms =
    PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS_DEFAULT;
#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic unsigned int peak_test_activation_waiters;
#endif
static _Atomic unsigned long long peak_exec_checkpoint_counter = 0;
static _Atomic unsigned int peak_exec_checkpoint_gate = 0;
#define PEAK_EXEC_CHECKPOINT_GATE_CLOSING (1U << 31)
#define PEAK_EXEC_CHECKPOINT_GATE_READERS \
    (PEAK_EXEC_CHECKPOINT_GATE_CLOSING - 1U)
/* Exec checkpoints are best-effort.  Do not let a canceled checkpoint reader
 * delay the application's normal exit indefinitely. */
#define PEAK_EXEC_CHECKPOINT_FINI_WAIT_TIMEOUT_MS 5000L
static pthread_mutex_t peak_exec_checkpoint_gate_mutex =
    PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t peak_exec_checkpoint_gate_cond;
static pthread_once_t peak_exec_checkpoint_gate_cond_once = PTHREAD_ONCE_INIT;
static _Atomic int peak_exec_checkpoint_gate_cond_ready = 0;
static _Atomic int peak_exec_checkpoint_fini_skip_warning_emitted = 0;
static _Atomic int peak_exec_checkpoint_gate_failure_warning_emitted = 0;
static _Atomic int peak_fini_completion_wait_warning_emitted = 0;
typedef enum {
    PEAK_FINI_NOT_STARTED = 0,
    PEAK_FINI_IN_PROGRESS = 1,
    PEAK_FINI_DONE = 2,
} PeakFiniState;

static _Atomic int peak_fini_state = PEAK_FINI_NOT_STARTED;

static int
peak_runtime_is_fork_child(void)
{
    pid_t owner = atomic_load_explicit(&peak_runtime_owner_pid,
                                       memory_order_acquire);

    return owner > 0 && getpid() != owner;
}

static void
peak_runtime_activation_cond_initialize(void)
{
#if defined(__linux__)
    pthread_condattr_t attr;
    int status;

    if (pthread_condattr_init(&attr) != 0) {
        return;
    }
    status = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (status == 0) {
        status = pthread_cond_init(&peak_runtime_activation_cond, &attr);
    }
    (void)pthread_condattr_destroy(&attr);
    if (status == 0) {
        atomic_store_explicit(&peak_runtime_activation_cond_ready, 1,
                              memory_order_release);
    }
#elif defined(__APPLE__)
    if (pthread_cond_init(&peak_runtime_activation_cond, NULL) == 0) {
        atomic_store_explicit(&peak_runtime_activation_cond_ready, 1,
                              memory_order_release);
    }
#endif
}

static gboolean
peak_runtime_activation_cond_is_ready(void)
{
    return pthread_once(&peak_runtime_activation_cond_once,
                        peak_runtime_activation_cond_initialize) == 0 &&
           atomic_load_explicit(&peak_runtime_activation_cond_ready,
                                memory_order_acquire) != 0;
}

static gboolean
peak_runtime_activation_deadline(struct timespec* started,
                                 struct timespec* deadline)
{
    unsigned int timeout_ms = peak_runtime_activation_wait_timeout_ms;

    if (clock_gettime(CLOCK_MONOTONIC, started) != 0) {
        return FALSE;
    }
    *deadline = *started;
    deadline->tv_sec += timeout_ms / 1000U;
    deadline->tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
    return TRUE;
}

static double
peak_runtime_activation_elapsed_ms(const struct timespec* started)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return -1.0;
    }
    return (double)(now.tv_sec - started->tv_sec) * 1000.0 +
           (double)(now.tv_nsec - started->tv_nsec) / 1000000.0;
}

static int
peak_runtime_activation_cond_timedwait(const struct timespec* deadline)
{
#if defined(__linux__)
    return pthread_cond_timedwait(&peak_runtime_activation_cond,
                                  &peak_runtime_activation_mutex,
                                  deadline);
#elif defined(__APPLE__)
    struct timespec now;
    struct timespec remaining;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return EINVAL;
    }
    remaining.tv_sec = deadline->tv_sec - now.tv_sec;
    remaining.tv_nsec = deadline->tv_nsec - now.tv_nsec;
    if (remaining.tv_nsec < 0) {
        remaining.tv_sec--;
        remaining.tv_nsec += 1000000000L;
    }
    if (remaining.tv_sec < 0 ||
        (remaining.tv_sec == 0 && remaining.tv_nsec == 0)) {
        return ETIMEDOUT;
    }
    return pthread_cond_timedwait_relative_np(&peak_runtime_activation_cond,
                                              &peak_runtime_activation_mutex,
                                              &remaining);
#else
    (void)deadline;
    return ENOTSUP;
#endif
}

static void
peak_runtime_activation_warn_wait_timeout(const char* reason,
                                          double elapsed_ms)
{
    int expected = 0;

    if (atomic_compare_exchange_strong_explicit(
            &peak_runtime_activation_wait_warning_emitted,
            &expected,
            1,
            memory_order_acq_rel,
            memory_order_acquire)) {
        if (elapsed_ms >= 0.0) {
            peak_log_warn(
                "[peak] runtime activation did not complete after %.3f ms "
                "(timeout=%u ms; %s); skipping dependent PEAK work so the "
                "application can continue\n",
                elapsed_ms, peak_runtime_activation_wait_timeout_ms, reason);
        } else {
            peak_log_warn(
                "[peak] runtime activation did not complete "
                "(elapsed unavailable; timeout=%u ms; %s); skipping dependent "
                "PEAK work so the application can continue\n",
                peak_runtime_activation_wait_timeout_ms, reason);
        }
    }
}

static void
peak_runtime_activation_wait_cancel(void* data)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    atomic_fetch_sub_explicit(&peak_test_activation_waiters, 1,
                              memory_order_release);
#endif
    (void)pthread_mutex_unlock((pthread_mutex_t*)data);
}

static PeakRuntimeActivationState
peak_runtime_activation_wait_for_terminal(void)
{
    struct timespec started;
    struct timespec deadline;
    int state = atomic_load_explicit(&peak_runtime_activation_state,
                                     memory_order_acquire);
    int wait_status = 0;

    if (state != PEAK_RUNTIME_ACTIVATION_IN_PROGRESS) {
        return (PeakRuntimeActivationState)state;
    }
    if (atomic_load_explicit(&peak_runtime_activation_owner_known,
                             memory_order_acquire) != 0 &&
        pthread_equal(pthread_self(), peak_runtime_activation_owner)) {
        return PEAK_RUNTIME_ACTIVATION_IN_PROGRESS;
    }
    if (!peak_runtime_activation_deadline(&started, &deadline)) {
        peak_runtime_activation_warn_wait_timeout("wait unavailable", -1.0);
        return PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT;
    }
    if (!peak_runtime_activation_cond_is_ready() ||
        pthread_mutex_lock(&peak_runtime_activation_mutex) != 0) {
        peak_runtime_activation_warn_wait_timeout(
            "wait unavailable",
            peak_runtime_activation_elapsed_ms(&started));
        return PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT;
    }
    pthread_cleanup_push(peak_runtime_activation_wait_cancel,
                         &peak_runtime_activation_mutex);
#ifdef PEAK_ENABLE_TEST_HOOKS
    atomic_fetch_add_explicit(&peak_test_activation_waiters, 1,
                              memory_order_release);
#endif
    while ((state = atomic_load_explicit(&peak_runtime_activation_state,
                                         memory_order_acquire)) ==
           PEAK_RUNTIME_ACTIVATION_IN_PROGRESS) {
        wait_status = peak_runtime_activation_cond_timedwait(&deadline);
        if (wait_status != 0) {
            break;
        }
    }
#ifdef PEAK_ENABLE_TEST_HOOKS
    atomic_fetch_sub_explicit(&peak_test_activation_waiters, 1,
                              memory_order_release);
#endif
    pthread_cleanup_pop(0);
    (void)pthread_mutex_unlock(&peak_runtime_activation_mutex);
    if (state == PEAK_RUNTIME_ACTIVATION_IN_PROGRESS) {
        peak_runtime_activation_warn_wait_timeout(
            wait_status == ETIMEDOUT ? "deadline expired" : "wait failed",
            peak_runtime_activation_elapsed_ms(&started));
        return PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT;
    }
    return (PeakRuntimeActivationState)state;
}

static void
peak_runtime_activation_publish(PeakRuntimeActivationState state)
{
    if (!peak_runtime_activation_cond_is_ready() ||
        pthread_mutex_lock(&peak_runtime_activation_mutex) != 0) {
        atomic_store_explicit(&peak_runtime_activation_state, state,
                              memory_order_release);
        return;
    }
    atomic_store_explicit(&peak_runtime_activation_state, state,
                          memory_order_release);
    (void)pthread_cond_broadcast(&peak_runtime_activation_cond);
    (void)pthread_mutex_unlock(&peak_runtime_activation_mutex);
}

/*
 * Close the READY -> IN_PROGRESS race against process teardown.  Once this
 * function changes READY to CANCELED, an MPI completion can no longer start
 * Gum/controller activation.  If activation won first, teardown waits for it
 * to publish ACTIVE before continuing.
 */
static PeakRuntimeActivationState
peak_runtime_close_activation_for_teardown(void)
{
    if (peak_runtime_is_fork_child()) {
        return (PeakRuntimeActivationState)atomic_load_explicit(
            &peak_runtime_activation_state, memory_order_acquire);
    }

    for (;;) {
        int state = atomic_load_explicit(&peak_runtime_activation_state,
                                         memory_order_acquire);

        if (state == PEAK_RUNTIME_ACTIVATION_READY) {
            int expected = PEAK_RUNTIME_ACTIVATION_READY;

            if (atomic_compare_exchange_weak_explicit(
                    &peak_runtime_activation_state,
                    &expected,
                    PEAK_RUNTIME_ACTIVATION_CANCELED,
                    memory_order_acq_rel,
                    memory_order_acquire)) {
                return PEAK_RUNTIME_ACTIVATION_CANCELED;
            }
            continue;
        }
        return peak_runtime_activation_wait_for_terminal();
    }
}

#ifdef PEAK_ENABLE_TEST_HOOKS
static _Atomic int peak_test_checkpoint_reader_pause = 0;
static _Atomic int peak_test_checkpoint_reader_held = 0;
static _Atomic int peak_test_checkpoint_reader_released = 0;
static _Atomic int peak_test_fini_waiting_for_reader = 0;
static _Atomic int peak_test_fini_checkpoint_wait_count = 0;
static _Atomic int peak_test_fini_checkpoint_timeout_observed = 0;
static _Atomic int peak_test_fini_completion_wait_count_value = 0;
static _Atomic int peak_test_activation_pause = 0;
static _Atomic int peak_test_activation_held = 0;
static _Atomic int peak_test_activation_released = 0;
static _Atomic int peak_test_activation_after_claim_pause = 0;
static _Atomic int peak_test_activation_after_claim_held = 0;
static _Atomic int peak_test_activation_after_claim_released = 0;
static _Atomic int peak_test_fail_heartbeat_create = 0;

PEAK_API int
peak_test_cpu_target_storage_allocated(void)
{
    return peak_need_detach != NULL || peak_detached != NULL;
}

void
peak_test_fail_heartbeat_create_once(void)
{
    atomic_store_explicit(&peak_test_fail_heartbeat_create,
                          1,
                          memory_order_release);
}

void peak_fini(void);

PEAK_EXEC_API void
peak_test_fini(void)
{
    peak_fini();
}

PEAK_EXEC_API void
peak_test_checkpoint_reader_pause_enable(void)
{
    atomic_store_explicit(&peak_test_checkpoint_reader_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_checkpoint_reader_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_fini_waiting_for_reader,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_fini_checkpoint_wait_count,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_fini_checkpoint_timeout_observed,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_fini_completion_wait_count_value,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_checkpoint_reader_pause,
                          1,
                          memory_order_release);
}

PEAK_EXEC_API int
peak_test_checkpoint_reader_is_held(void)
{
    return atomic_load_explicit(&peak_test_checkpoint_reader_held,
                                memory_order_acquire);
}

PEAK_EXEC_API void
peak_test_checkpoint_reader_release(void)
{
    atomic_store_explicit(&peak_test_checkpoint_reader_released,
                          1,
                          memory_order_release);
}

PEAK_EXEC_API int
peak_test_fini_waiting_for_checkpoint_reader(void)
{
    return atomic_load_explicit(&peak_test_fini_waiting_for_reader,
                                memory_order_acquire);
}

PEAK_EXEC_API int
peak_test_fini_checkpoint_reader_wait_count(void)
{
    return atomic_load_explicit(&peak_test_fini_checkpoint_wait_count,
                                memory_order_acquire);
}

PEAK_EXEC_API int
peak_test_fini_checkpoint_reader_timeout_observed(void)
{
    return atomic_load_explicit(&peak_test_fini_checkpoint_timeout_observed,
                                memory_order_acquire);
}

PEAK_EXEC_API int
peak_test_fini_completion_wait_count(void)
{
    return atomic_load_explicit(&peak_test_fini_completion_wait_count_value,
                                memory_order_acquire);
}

PEAK_EXEC_API void
peak_test_activation_pause_enable(void)
{
    atomic_store_explicit(&peak_test_activation_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_activation_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_activation_pause,
                          1,
                          memory_order_release);
}

PEAK_EXEC_API int
peak_test_activation_is_held(void)
{
    return atomic_load_explicit(&peak_test_activation_held,
                                memory_order_acquire);
}

PEAK_EXEC_API void
peak_test_activation_release(void)
{
    atomic_store_explicit(&peak_test_activation_released,
                          1,
                          memory_order_release);
}

PEAK_EXEC_API void
peak_test_activation_pause_after_claim_enable(void)
{
    atomic_store_explicit(&peak_test_activation_after_claim_released,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_activation_after_claim_held,
                          0,
                          memory_order_release);
    atomic_store_explicit(&peak_test_activation_after_claim_pause,
                          1,
                          memory_order_release);
}

PEAK_EXEC_API int
peak_test_activation_after_claim_is_held(void)
{
    return atomic_load_explicit(&peak_test_activation_after_claim_held,
                                memory_order_acquire);
}

PEAK_EXEC_API void
peak_test_activation_after_claim_release(void)
{
    atomic_store_explicit(&peak_test_activation_after_claim_released,
                          1,
                          memory_order_release);
}

PEAK_EXEC_API unsigned int
peak_test_activation_waiter_count(void)
{
    return atomic_load_explicit(&peak_test_activation_waiters,
                                memory_order_acquire);
}

static void
peak_test_checkpoint_reader_pause_after_acquire(void)
{
    if (atomic_load_explicit(&peak_test_checkpoint_reader_pause,
                             memory_order_acquire) == 0) {
        return;
    }

    atomic_store_explicit(&peak_test_checkpoint_reader_held,
                          1,
                          memory_order_release);
    while (atomic_load_explicit(&peak_test_checkpoint_reader_released,
                                memory_order_acquire) == 0) {
        pthread_testcancel();
        sched_yield();
    }
}

static void
peak_test_activation_pause_before_claim(void)
{
    if (atomic_load_explicit(&peak_test_activation_pause,
                             memory_order_acquire) == 0) {
        return;
    }

    atomic_store_explicit(&peak_test_activation_held,
                          1,
                          memory_order_release);
    while (atomic_load_explicit(&peak_test_activation_released,
                                memory_order_acquire) == 0) {
        sched_yield();
    }
    atomic_store_explicit(&peak_test_activation_pause,
                          0,
                          memory_order_release);
}

static void
peak_test_activation_pause_after_claim(void)
{
    if (atomic_load_explicit(&peak_test_activation_after_claim_pause,
                             memory_order_acquire) == 0) {
        return;
    }
    atomic_store_explicit(&peak_test_activation_after_claim_held,
                          1,
                          memory_order_release);
    while (atomic_load_explicit(&peak_test_activation_after_claim_released,
                                memory_order_acquire) == 0) {
        sched_yield();
    }
    atomic_store_explicit(&peak_test_activation_after_claim_pause,
                          0,
                          memory_order_release);
}
#endif

static void
peak_exec_checkpoint_gate_cond_initialize(void)
{
#if defined(__linux__)
    pthread_condattr_t attr;
#endif
    int status;

#if defined(__linux__)
    if (pthread_condattr_init(&attr) != 0) {
        return;
    }
    status = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (status == 0) {
        status = pthread_cond_init(&peak_exec_checkpoint_gate_cond, &attr);
    }
    (void)pthread_condattr_destroy(&attr);
#elif defined(__APPLE__)
    status = pthread_cond_init(&peak_exec_checkpoint_gate_cond, NULL);
#else
    return;
#endif
    if (status == 0) {
        atomic_store_explicit(&peak_exec_checkpoint_gate_cond_ready,
                              1,
                              memory_order_release);
    }
}

static gboolean
peak_exec_checkpoint_gate_cond_is_ready(void)
{
    if (pthread_once(&peak_exec_checkpoint_gate_cond_once,
                     peak_exec_checkpoint_gate_cond_initialize) != 0) {
        return FALSE;
    }
    return atomic_load_explicit(&peak_exec_checkpoint_gate_cond_ready,
                                memory_order_acquire) != 0;
}

static gboolean
peak_exec_checkpoint_deadline(struct timespec* deadline)
{
#if defined(__linux__) || defined(__APPLE__)
    if (clock_gettime(
            CLOCK_MONOTONIC,
            deadline) != 0) {
        return FALSE;
    }
    deadline->tv_sec += PEAK_EXEC_CHECKPOINT_FINI_WAIT_TIMEOUT_MS / 1000L;
    deadline->tv_nsec +=
        (PEAK_EXEC_CHECKPOINT_FINI_WAIT_TIMEOUT_MS % 1000L) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
    return TRUE;
#else
    (void)deadline;
    return FALSE;
#endif
}

static int
peak_exec_checkpoint_cond_timedwait(const struct timespec* deadline)
{
#if defined(__linux__)
    return pthread_cond_timedwait(&peak_exec_checkpoint_gate_cond,
                                  &peak_exec_checkpoint_gate_mutex,
                                  deadline);
#elif defined(__APPLE__)
    struct timespec now;
    struct timespec remaining;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return EINVAL;
    }
    remaining.tv_sec = deadline->tv_sec - now.tv_sec;
    remaining.tv_nsec = deadline->tv_nsec - now.tv_nsec;
    if (remaining.tv_nsec < 0) {
        remaining.tv_sec--;
        remaining.tv_nsec += 1000000000L;
    }
    if (remaining.tv_sec < 0 ||
        (remaining.tv_sec == 0 && remaining.tv_nsec == 0)) {
        return ETIMEDOUT;
    }
    return pthread_cond_timedwait_relative_np(&peak_exec_checkpoint_gate_cond,
                                              &peak_exec_checkpoint_gate_mutex,
                                              &remaining);
#else
    (void)deadline;
    return ENOTSUP;
#endif
}

static void
peak_exec_checkpoint_warn_gate_failure(const char* operation)
{
    int expected = 0;

    if (atomic_compare_exchange_strong_explicit(
            &peak_exec_checkpoint_gate_failure_warning_emitted,
            &expected,
            1,
            memory_order_acq_rel,
            memory_order_acquire)) {
        peak_log_warn("[peak] Exec checkpoint gate %s failed; skipping unsafe teardown\n",
                      operation);
    }
}

static void
peak_exec_checkpoint_warn_fini_skip(const char* reason)
{
    int expected = 0;

    if (atomic_compare_exchange_strong_explicit(
            &peak_exec_checkpoint_fini_skip_warning_emitted,
            &expected,
            1,
            memory_order_acq_rel,
            memory_order_acquire)) {
        peak_log_warn(
            "[peak] Exec checkpoint readers did not drain (%s); skipping "
            "PEAK final report and teardown "
            "so application exit can continue\n",
            reason);
    }
}

static gboolean
peak_exec_checkpoint_wait_for_readers(gboolean* gate_unlock_failed)
{
    struct timespec deadline;
    gboolean drained = TRUE;

    int wait_status = 0;
    const char* failure_reason = NULL;

    *gate_unlock_failed = FALSE;

    if ((atomic_load_explicit(&peak_exec_checkpoint_gate,
                              memory_order_acquire) &
         PEAK_EXEC_CHECKPOINT_GATE_READERS) == 0) {
        return TRUE;
    }
    if (!peak_exec_checkpoint_gate_cond_is_ready() ||
        !peak_exec_checkpoint_deadline(&deadline)) {
        peak_exec_checkpoint_warn_fini_skip("checkpoint wait unavailable");
        return FALSE;
    }
    if (pthread_mutex_lock(&peak_exec_checkpoint_gate_mutex) != 0) {
        peak_exec_checkpoint_warn_fini_skip("checkpoint gate lock failed");
        return FALSE;
    }
    while ((atomic_load_explicit(&peak_exec_checkpoint_gate,
                                 memory_order_acquire) &
            PEAK_EXEC_CHECKPOINT_GATE_READERS) != 0) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        atomic_store_explicit(&peak_test_fini_waiting_for_reader,
                              1,
                              memory_order_release);
        atomic_fetch_add_explicit(&peak_test_fini_checkpoint_wait_count,
                                  1,
                                  memory_order_release);
#endif
        wait_status = peak_exec_checkpoint_cond_timedwait(&deadline);
        if (wait_status != 0) {
            drained = FALSE;
            failure_reason = wait_status == ETIMEDOUT ?
                "finalization deadline expired" : "checkpoint wait failed";
            break;
        }
    }
    if (pthread_mutex_unlock(&peak_exec_checkpoint_gate_mutex) != 0) {
        drained = FALSE;
        failure_reason = "checkpoint gate unlock failed";
        *gate_unlock_failed = TRUE;
    }

    if (!drained) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        if (wait_status == ETIMEDOUT) {
            atomic_store_explicit(&peak_test_fini_checkpoint_timeout_observed,
                                  1,
                                  memory_order_release);
        }
#endif
        peak_exec_checkpoint_warn_fini_skip(failure_reason);
    }
    return drained;
}

static void
peak_fini_publish_done_without_gate(void)
{
    atomic_store_explicit(&peak_fini_state,
                          PEAK_FINI_DONE,
                          memory_order_release);
    peak_exec_checkpoint_warn_gate_failure("completion publication after unlock failure");
}

static void
peak_fini_publish_done(void)
{
    if (!peak_exec_checkpoint_gate_cond_is_ready()) {
        atomic_store_explicit(&peak_fini_state,
                              PEAK_FINI_DONE,
                              memory_order_release);
        return;
    }

    if (pthread_mutex_lock(&peak_exec_checkpoint_gate_mutex) != 0) {
        atomic_store_explicit(&peak_fini_state,
                              PEAK_FINI_DONE,
                              memory_order_release);
        peak_exec_checkpoint_warn_gate_failure("completion publication lock");
        return;
    }
    atomic_store_explicit(&peak_fini_state,
                          PEAK_FINI_DONE,
                          memory_order_release);
    if (pthread_cond_broadcast(&peak_exec_checkpoint_gate_cond) != 0) {
        peak_exec_checkpoint_warn_gate_failure("completion broadcast");
    }
    if (pthread_mutex_unlock(&peak_exec_checkpoint_gate_mutex) != 0) {
        peak_exec_checkpoint_warn_gate_failure("completion publication unlock");
    }
}

static void
peak_fini_wait_for_completion(void)
{
    struct timespec deadline;
    int wait_status = 0;
    gboolean still_in_progress;
    int warning_expected = 0;

    if (atomic_load_explicit(&peak_fini_state, memory_order_acquire) !=
        PEAK_FINI_IN_PROGRESS) {
        return;
    }
    if (!peak_exec_checkpoint_gate_cond_is_ready() ||
        !peak_exec_checkpoint_deadline(&deadline)) {
        if (atomic_compare_exchange_strong_explicit(
                &peak_fini_completion_wait_warning_emitted,
                &warning_expected,
                1,
                memory_order_acq_rel,
                memory_order_acquire)) {
            peak_log_warn("[peak] Finalization completion wait unavailable; returning without cleanup\n");
        }
        return;
    }

    if (pthread_mutex_lock(&peak_exec_checkpoint_gate_mutex) != 0) {
        peak_exec_checkpoint_warn_gate_failure("completion wait lock");
        return;
    }
    while (atomic_load_explicit(&peak_fini_state, memory_order_acquire) ==
           PEAK_FINI_IN_PROGRESS) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        atomic_fetch_add_explicit(&peak_test_fini_completion_wait_count_value,
                                  1,
                                  memory_order_release);
#endif
        wait_status = peak_exec_checkpoint_cond_timedwait(&deadline);
        if (wait_status != 0) {
            break;
        }
    }
    still_in_progress =
        atomic_load_explicit(&peak_fini_state, memory_order_acquire) ==
        PEAK_FINI_IN_PROGRESS;
    if (pthread_mutex_unlock(&peak_exec_checkpoint_gate_mutex) != 0) {
        peak_exec_checkpoint_warn_gate_failure("completion wait unlock");
        return;
    }
    if (wait_status != 0 && still_in_progress &&
        atomic_compare_exchange_strong_explicit(
            &peak_fini_completion_wait_warning_emitted,
            &warning_expected,
            1,
            memory_order_acq_rel,
            memory_order_acquire)) {
        peak_log_warn("[peak] Finalization completion wait %s; returning without cleanup\n",
                      wait_status == ETIMEDOUT ? "timed out" : "failed");
    }
}

static int
peak_exec_checkpoint_reader_acquire(void)
{
    unsigned int observed =
        atomic_load_explicit(&peak_exec_checkpoint_gate,
                             memory_order_acquire);

    for (;;) {
        if ((observed & PEAK_EXEC_CHECKPOINT_GATE_CLOSING) != 0 ||
            (observed & PEAK_EXEC_CHECKPOINT_GATE_READERS) ==
                PEAK_EXEC_CHECKPOINT_GATE_READERS) {
            return 0;
        }
        if (atomic_compare_exchange_weak_explicit(
                &peak_exec_checkpoint_gate,
                &observed,
                observed + 1U,
                memory_order_acq_rel,
                memory_order_acquire)) {
            return 1;
        }
    }
}

static void
peak_exec_checkpoint_reader_release(void)
{
    if (!peak_exec_checkpoint_gate_cond_is_ready()) {
        atomic_fetch_sub_explicit(&peak_exec_checkpoint_gate,
                                  1U,
                                  memory_order_release);
        return;
    }

    if (pthread_mutex_lock(&peak_exec_checkpoint_gate_mutex) != 0) {
        peak_exec_checkpoint_warn_gate_failure("reader release lock");
        return;
    }
    atomic_fetch_sub_explicit(&peak_exec_checkpoint_gate,
                              1U,
                              memory_order_release);
    if (pthread_cond_broadcast(&peak_exec_checkpoint_gate_cond) != 0) {
        peak_exec_checkpoint_warn_gate_failure("reader release broadcast");
    }
    if (pthread_mutex_unlock(&peak_exec_checkpoint_gate_mutex) != 0) {
        peak_exec_checkpoint_warn_gate_failure("reader release unlock");
    }
}

static gboolean
peak_fini_cancellation_disable(int* saved_state)
{
    return pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, saved_state) == 0;
}

static void
peak_fini_cancellation_restore(int saved_state)
{
    if (pthread_setcancelstate(saved_state, NULL) != 0) {
        peak_log_warn("[peak] Failed to restore finalizer cancellation state\n");
    }
}

static gboolean
peak_has_requested_work(void)
{
    return peak_requested_work.cpu ||
           peak_requested_work.gpu ||
           peak_requested_work.memory ||
           peak_requested_work.jit;
}

static PeakProfilerCapabilityManifest
peak_build_capability_manifest(PeakRequestedWork work)
{
    PeakProfilerCapabilityManifest manifest = {0};

    manifest.compiled =
        PEAK_CAPABILITY_CPU_TARGET |
        PEAK_CAPABILITY_LOCAL_REPORT |
        PEAK_CAPABILITY_SOCKET_REPORT;
#if defined(PEAK_HAVE_GUM_PEAK_PC_API) || \
    defined(PEAK_HAVE_GUM_DARWIN_PATCH_API)
    manifest.compiled |= PEAK_CAPABILITY_STRICT_MUTATION;
#endif
#ifdef PEAK_ENABLE_TEST_HOOKS
    if (getenv("PEAK_TEST_HIDE_COMPILED_STRICT_MUTATION") != NULL) {
        manifest.compiled &= ~PEAK_CAPABILITY_STRICT_MUTATION;
    }
#endif
#ifdef HAVE_CUDA
    manifest.compiled |= PEAK_CAPABILITY_CUDA;
    manifest.cuda_compiled_apis =
        cuda_interceptor_compiled_api_mask();
#ifdef PEAK_ENABLE_TEST_HOOKS
    if (getenv("PEAK_TEST_HIDE_COMPILED_CUDA") != NULL) {
        manifest.compiled &= ~PEAK_CAPABILITY_CUDA;
        manifest.cuda_compiled_apis = 0;
    }
#endif
#endif
#if !defined(__APPLE__)
    manifest.compiled |=
        PEAK_CAPABILITY_MEMORY |
        PEAK_CAPABILITY_JIT |
        PEAK_CAPABILITY_DYNAMIC_DSO;
#endif
#ifdef HAVE_MPI
    manifest.compiled |= PEAK_CAPABILITY_MPI_REPORT;
#endif
    if (work.cpu) {
        manifest.requested |=
            PEAK_CAPABILITY_CPU_TARGET |
            PEAK_CAPABILITY_STRICT_MUTATION;
    }
    if (work.gpu) {
        manifest.requested |= PEAK_CAPABILITY_CUDA;
    }
    if (work.memory) {
        manifest.requested |= PEAK_CAPABILITY_MEMORY;
    }
    if (work.jit) {
        manifest.requested |= PEAK_CAPABILITY_JIT;
    }
    return manifest;
}

static void
peak_freeze_capability_requests(void)
{
    PeakProfilerCapabilityManifest manifest =
        peak_build_capability_manifest(peak_requested_work);
    peak_report_capability_reset(&manifest);
}

static void
peak_disable_uncompiled_requested_work(void)
{
    PeakProfilerCapabilityManifest manifest =
        peak_report_capability_manifest();
    uint32_t unavailable = manifest.requested & ~manifest.compiled;

    if ((unavailable & PEAK_CAPABILITY_CUDA) != 0) {
        peak_requested_work.gpu = FALSE;
        peak_report_capability_note_failed(PEAK_CAPABILITY_CUDA);
        peak_report_snapshot_note_degraded(
            PEAK_PROFILER_DEGRADED_CUDA,
            "requested CUDA backend is not compiled into this PEAK build");
    }
    if ((unavailable & PEAK_CAPABILITY_MEMORY) != 0) {
        peak_requested_work.memory = FALSE;
        peak_memory_profile = FALSE;
        peak_memory_track_all = FALSE;
        peak_report_capability_note_failed(PEAK_CAPABILITY_MEMORY);
        peak_report_snapshot_note_degraded(
            PEAK_PROFILER_DEGRADED_MEMORY_TRACKING,
#if defined(__APPLE__)
            "rejecting PEAK_MEMORY_PROFILE on macOS; only named CPU profiling is supported");
#else
            "requested memory backend is not compiled into this PEAK build");
#endif
    }
    if ((unavailable & PEAK_CAPABILITY_JIT) != 0) {
        peak_requested_work.jit = FALSE;
        peak_report_capability_note_failed(PEAK_CAPABILITY_JIT);
        peak_report_snapshot_note_degraded(
            PEAK_PROFILER_DEGRADED_JIT,
            "requested JIT backend is not compiled into this PEAK build");
    }
}

static uint32_t
peak_output_capability(PeakOutputAggregationMode mode)
{
    if (mode == PEAK_OUTPUT_AGGREGATION_MPI) {
        return PEAK_CAPABILITY_MPI_REPORT;
    }
    if (mode == PEAK_OUTPUT_AGGREGATION_SOCKET) {
        return PEAK_CAPABILITY_SOCKET_REPORT;
    }
    return PEAK_CAPABILITY_LOCAL_REPORT;
}

#ifdef HAVE_MPI
static gboolean
peak_env_value_truthy(const char* value)
{
    return value != NULL &&
           (g_ascii_strcasecmp(value, "1") == 0 ||
            g_ascii_strcasecmp(value, "true") == 0 ||
            g_ascii_strcasecmp(value, "yes") == 0 ||
            g_ascii_strcasecmp(value, "on") == 0);
}

static PeakOutputAggregationMode
peak_output_aggregation_mode_from_value(const char* name,
                                        const char* value,
                                        gboolean legacy_collective)
{
    if (value == NULL || value[0] == '\0') {
        return PEAK_OUTPUT_AGGREGATION_MPI;
    }

    if (legacy_collective && peak_env_value_truthy(value)) {
        return PEAK_OUTPUT_AGGREGATION_MPI;
    }

    if (g_ascii_strcasecmp(value, "mpi") == 0 ||
        g_ascii_strcasecmp(value, "collective") == 0 ||
        peak_env_value_truthy(value)) {
        return PEAK_OUTPUT_AGGREGATION_MPI;
    }

    if (g_ascii_strcasecmp(value, "socket") == 0 ||
        g_ascii_strcasecmp(value, "tcp") == 0 ||
        g_ascii_strcasecmp(value, "interconnect") == 0) {
        return PEAK_OUTPUT_AGGREGATION_SOCKET;
    }

    if (g_ascii_strcasecmp(value, "0") == 0 ||
        g_ascii_strcasecmp(value, "false") == 0 ||
        g_ascii_strcasecmp(value, "no") == 0 ||
        g_ascii_strcasecmp(value, "off") == 0 ||
        g_ascii_strcasecmp(value, "none") == 0 ||
        g_ascii_strcasecmp(value, "local") == 0 ||
        g_ascii_strcasecmp(value, "rank-local") == 0) {
        return PEAK_OUTPUT_AGGREGATION_LOCAL;
    }

    g_printerr("[peak] Unknown %s=%s; disabling aggregate output\n",
               name,
               value);
    return PEAK_OUTPUT_AGGREGATION_LOCAL;
}

#ifndef PEAK_ATTACH_RUNTIME
static gboolean
peak_mpi_real_finalize_config_allowed(void)
{
    const char* value = getenv(PEAK_MPI_REAL_FINALIZE_ENV);

    if (value != NULL && value[0] != '\0') {
        return peak_env_value_truthy(value);
    }
    return TRUE;
}

#endif

static PeakOutputAggregationMode
peak_output_aggregation_mode(void)
{
    const char* aggregation = getenv(PEAK_OUTPUT_AGGREGATION_ENV);
    const char* value = getenv(PEAK_MPI_COLLECTIVE_OUTPUT_ENV);

    if (aggregation != NULL && aggregation[0] != '\0') {
        return peak_output_aggregation_mode_from_value(
            PEAK_OUTPUT_AGGREGATION_ENV,
            aggregation,
            FALSE);
    }

    if (value != NULL && value[0] != '\0') {
        return peak_output_aggregation_mode_from_value(
            PEAK_MPI_COLLECTIVE_OUTPUT_ENV,
            value,
            TRUE);
    }

#ifdef PEAK_ATTACH_RUNTIME
    return PEAK_OUTPUT_AGGREGATION_LOCAL;
#else
    return PEAK_OUTPUT_AGGREGATION_MPI;
#endif
}

#endif

static size_t
peak_deduplicate_target_names(char** targets, size_t count)
{
    size_t unique_count = 0;

    for (size_t i = 0; i < count; i++) {
        gboolean duplicate = FALSE;
        for (size_t j = 0; j < unique_count; j++) {
            if (strcmp(targets[i], targets[j]) == 0) {
                duplicate = TRUE;
                break;
            }
        }
        if (duplicate) {
            free(targets[i]);
        } else {
            targets[unique_count++] = targets[i];
        }
    }
    return unique_count;
}

#ifdef HAVE_MPI
static gboolean
peak_mpi_activation_policy_post_init(void)
{
    const char* value = getenv(PEAK_MPI_ACTIVATION_POLICY_ENV);

    if (value == NULL || value[0] == '\0' ||
        g_ascii_strcasecmp(value, "immediate") == 0) {
        return FALSE;
    }
    if (g_ascii_strcasecmp(value, "post-init") == 0 ||
        g_ascii_strcasecmp(value, "defer") == 0 ||
        g_ascii_strcasecmp(value, "deferred") == 0) {
        return TRUE;
    }

    peak_log_warn(
        "[peak] invalid %s=%s; using immediate activation\n",
        PEAK_MPI_ACTIVATION_POLICY_ENV,
        value);
    return FALSE;
}
#endif

#ifdef PEAK_ATTACH_RUNTIME
static size_t peak_attach_cpu_installed;
static size_t peak_attach_cpu_pending;
static size_t peak_attach_cpu_total;
#if defined(__linux__) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
static gboolean peak_attach_memory_guard_refused;
#endif


static void
peak_attach_capture_cpu_startup(void)
{
    extern gpointer *hook_address;
    peak_attach_cpu_total = peak_hook_address_count;
    peak_attach_cpu_pending = peak_general_listener_startup_pending_target_count();
    for (size_t i = 0; i < peak_attach_cpu_total; i++) {
        if (hook_address[i] != NULL)
            peak_attach_cpu_installed++;
    }
}
#endif

#ifdef PEAK_HAVE_FORK_PROFILE
static void peak_fork_profile_child(void);
static void peak_fork_profile_early_child(void);
static pid_t profile_pid;
#endif

static void
peak_start_heartbeat(void)
{
    pthread_mutex_lock(&heartbeat_mutex);
    atomic_store(&heartbeat_running, true);
    pthread_mutex_unlock(&heartbeat_mutex);
    int heartbeat_create_result;
#ifdef PEAK_ENABLE_TEST_HOOKS
    if (atomic_exchange_explicit(&peak_test_fail_heartbeat_create,
                                 0,
                                 memory_order_acq_rel) != 0 ||
        (getenv("PEAK_TEST_FAIL_HEARTBEAT_CREATE") != NULL &&
         getenv("PEAK_TEST_FAIL_HEARTBEAT_CREATE")[0] != '\0')) {
        heartbeat_create_result = EAGAIN;
    } else
#endif
    {
        pthread_listener_mark_next_created_thread_helper();
        heartbeat_create_result = pthread_create(&heartbeat_thread,
                                                  NULL,
                                                  peak_heartbeat_monitor,
                                                  args);
    }
    if (heartbeat_create_result != 0) {
        peak_report_snapshot_note_degraded(
            PEAK_PROFILER_DEGRADED_HEARTBEAT,
            "heartbeat thread creation failed");
        g_free(args);
        args = NULL;
        g_free(heartbeat_overhead);
        heartbeat_overhead = NULL;
        heartbeat_time = 0;
        pthread_mutex_lock(&heartbeat_mutex);
        atomic_store(&heartbeat_running, false);
        pthread_mutex_unlock(&heartbeat_mutex);
    } else {
        atomic_store_explicit(&peak_heartbeat_started,
                              1,
                              memory_order_release);
    }
}

static void
peak_activate_runtime(void)
{
    int expected = PEAK_RUNTIME_ACTIVATION_READY;
    gboolean jit_provider_active = FALSE;
    gboolean strict_mutation_active = FALSE;

#ifdef PEAK_ENABLE_TEST_HOOKS
    peak_test_activation_pause_before_claim();
#endif
    if (!atomic_compare_exchange_strong_explicit(
            &peak_runtime_activation_state,
            &expected,
            PEAK_RUNTIME_ACTIVATION_IN_PROGRESS,
            memory_order_acq_rel,
            memory_order_acquire)) {
        if (expected == PEAK_RUNTIME_ACTIVATION_IN_PROGRESS) {
            (void)peak_runtime_activation_wait_for_terminal();
        }
        return;
    }
    peak_runtime_activation_owner = pthread_self();
    atomic_store_explicit(&peak_runtime_activation_owner_known,
                          1,
                          memory_order_release);
#ifdef PEAK_ENABLE_TEST_HOOKS
    peak_test_activation_pause_after_claim();
#endif

#if defined(__APPLE__)
    /* Preload startup retains its single-threaded bootstrap requirement.
     * Injection may proceed only with the explicit staged Gum API: allocation
     * and metadata preparation run before Mach peers are suspended. */
    gboolean staged_attach_bootstrap = FALSE;
#if defined(PEAK_ATTACH_RUNTIME) && defined(PEAK_HAVE_GUM_DARWIN_PATCH_API) && \
    PEAK_GUM_DARWIN_STAGED_ATTACH_API_VERSION >= 1
    staged_attach_bootstrap = peak_gum_darwin_staged_attach_supported();
#endif
    if (!peak_general_listener_startup_attach_can_skip_stop() &&
        !staged_attach_bootstrap) {
        peak_log_warn(
            "[peak] refusing macOS runtime activation because the process is already multithreaded; Darwin Gum bootstrap requires single-threaded startup and no Gum hooks were installed\n");
        peak_runtime_activation_publish(PEAK_RUNTIME_ACTIVATION_REJECTED);
        return;
    }
#endif

    /*
     * The default path reaches this point before application main. An MPI rank
     * using PEAK_MPI_ACTIVATION_POLICY=post-init reaches it only after a
     * successful MPI_Init* return, with no earlier Gum state or code mutation.
     */
#if !defined(PEAK_ATTACH_RUNTIME)
    if (!gum_interceptor_peak_unwind_lifecycle_init()) {
        peak_log_warn(
            "[peak] refusing runtime activation because Gum thread-context cleanup was already initialized\n");
        peak_runtime_activation_publish(PEAK_RUNTIME_ACTIVATION_REJECTED);
        return;
    }
#ifdef PEAK_HAVE_FORK_PROFILE
    /* Use the embedded Gum heap for GLib slices too. A thread creating its
     * first Gum context after fork cannot use a magazine cache locked by
     * a vanished thread. This only configures the devkit's private GLib. */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    g_slice_set_config(G_SLICE_CONFIG_ALWAYS_MALLOC, TRUE);
    G_GNUC_END_IGNORE_DEPRECATIONS
#endif
    gum_init_embedded();
#endif

    atomic_store_explicit(&peak_runtime_owner_pid,
                          getpid(),
                          memory_order_release);

#ifdef PEAK_HAVE_STARTUP_SYMBOL_SCOPE
    if (peak_requested_work.cpu && !peak_requested_work.gpu)
        peak_general_listener_startup_symbols_begin();
#endif
    pthread_listener_attach();
#ifdef PEAK_ATTACH_RUNTIME
    if (!pthread_listener_attach_ready()) {
        peak_log_warn("[peak] refusing attach activation because safe pthread interception could not be installed\n");
        peak_runtime_activation_publish(PEAK_RUNTIME_ACTIVATION_REJECTED);
        return;
    }
    if (!peak_filesystem_stat_guard_attach()) {
        peak_log_warn("[peak] refusing attach activation because filesystem-stat guards could not be installed safely\n");
        peak_runtime_activation_publish(PEAK_RUNTIME_ACTIVATION_REJECTED);
        return;
    }
#endif
    if (peak_hook_address_count > 0
#ifdef HAVE_MPI
        && !found_MPI
#endif
    ) {
        peak_detach_controller_warmup_backend();
    }
#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
    if (found_MPI && mpi_interceptor_attach() != 0) {
        if (peak_requested_output_aggregation ==
            PEAK_OUTPUT_AGGREGATION_MPI) {
            peak_report_capability_note_failed(
                PEAK_CAPABILITY_MPI_REPORT);
        }
        found_MPI = 0;
    }
#endif
#ifdef HAVE_CUDA
    if (peak_requested_work.gpu) {
        int cuda_attach_result = cuda_interceptor_attach();
        PeakCudaCapabilities capabilities =
            cuda_interceptor_get_capabilities();

        peak_report_capability_set_cuda_apis(
            capabilities.compiled_apis,
            capabilities.found_apis,
            capabilities.installed_apis,
            capabilities.failed_apis);
        if (capabilities.active) {
            peak_report_capability_note_active(PEAK_CAPABILITY_CUDA);
        }
        if (capabilities.partial) {
            peak_report_capability_note_partial(PEAK_CAPABILITY_CUDA);
        }
        if (cuda_attach_result != GUM_REPLACE_OK || !capabilities.active) {
            peak_report_capability_note_failed(PEAK_CAPABILITY_CUDA);
        }
        if (!capabilities.active) {
            peak_report_snapshot_note_degraded(
                PEAK_PROFILER_DEGRADED_CUDA,
                "CUDA interception unavailable");
        }
    }
#endif
    /* General-listener hooks depend on pthread and MPI interception setup. */
    if (peak_requested_work.cpu) {
        peak_need_detach = g_new0(gboolean, peak_hook_address_count);
        peak_detached = g_new0(gboolean, peak_hook_address_count);
    }
#if !defined(__APPLE__)
    if (peak_requested_work.jit) {
        peak_jit_provider_enable();
        jit_provider_active = peak_jit_provider_is_active();
        if (jit_provider_active) {
            peak_report_capability_note_active(PEAK_CAPABILITY_JIT);
        } else {
            peak_report_capability_note_failed(PEAK_CAPABILITY_JIT);
            peak_report_snapshot_note_degraded(
                PEAK_PROFILER_DEGRADED_JIT,
                "JIT provider unavailable");
        }
    }
#endif
    /*
     * This is the post-MPI module rescan. Gum initialization and this scan
     * both occur in the deferred activation, so symbol lookup sees UCX,
     * libfabric, libnuma, and any other providers that MPI_Init loaded before
     * target attachment begins.
     */
    if (peak_requested_work.cpu) {
        PeakProfilerCapabilityManifest capabilities;

        peak_general_listener_attach();
#ifdef PEAK_ATTACH_RUNTIME
        peak_attach_capture_cpu_startup();
#endif
        peak_report_capability_note_active(PEAK_CAPABILITY_CPU_TARGET);
        capabilities = peak_report_capability_manifest();
        strict_mutation_active =
            (capabilities.compiled &
             PEAK_CAPABILITY_STRICT_MUTATION) != 0;
#if !defined(PEAK_HAVE_GUM_DARWIN_PATCH_API)
        strict_mutation_active = strict_mutation_active &&
            peak_detach_controller_strict_batch_supported();
#endif
        if (strict_mutation_active) {
            peak_report_capability_note_active(
                PEAK_CAPABILITY_STRICT_MUTATION);
        } else {
            peak_report_capability_note_partial(
                PEAK_CAPABILITY_STRICT_MUTATION);
            peak_report_capability_note_failed(
                PEAK_CAPABILITY_STRICT_MUTATION);
        }
    }
#if !defined(__APPLE__)
    gboolean need_dynamic_attach = peak_requested_work.cpu &&
        peak_general_listener_needs_dynamic_attach();
    gboolean dynamic_attach_listener_ready = FALSE;
    if (need_dynamic_attach) {
        peak_report_capability_note_requested(
            PEAK_CAPABILITY_DYNAMIC_DSO);
        dynamic_attach_listener_ready = dlopen_interceptor_attach() == 0;
        if (!dynamic_attach_listener_ready) {
            peak_report_capability_note_failed(
                PEAK_CAPABILITY_DYNAMIC_DSO);
            peak_report_snapshot_note_degraded(
                PEAK_PROFILER_DEGRADED_DYNAMIC_DSO,
                "dynamic DSO listener unavailable");
        }
    }
#endif
#ifdef PEAK_HAVE_STARTUP_SYMBOL_SCOPE
    peak_target_startup_symbols_end();
#endif
    peak_main_time = peak_second();
    peak_general_listener_note_runtime_start(peak_main_time);
    if (peak_requested_work.cpu && strict_mutation_active &&
        heartbeat_time != 0) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        if (getenv("PEAK_TEST_FAIL_HEARTBEAT_SETUP_ALLOCATION") != NULL) {
            heartbeat_overhead = NULL;
            args = NULL;
        } else
#endif
        {
        heartbeat_overhead = g_try_new0(gdouble, peak_hook_address_count);
        args = g_try_new0(PeakHeartbeatArgs, 1);
        }
        if ((peak_hook_address_count != 0 && heartbeat_overhead == NULL) ||
            args == NULL) {
            peak_report_snapshot_note_degraded(
                PEAK_PROFILER_DEGRADED_HEARTBEAT,
                "heartbeat setup allocation failed");
            g_free(args);
            args = NULL;
            g_free(heartbeat_overhead);
            heartbeat_overhead = NULL;
            heartbeat_time = 0;
        }
    }
    if (peak_requested_work.cpu && strict_mutation_active &&
        heartbeat_time != 0) {
        args->heartbeat_time = heartbeat_time;
        args->check_interval = check_interval;
        args->hb_min_us = hb_min_us;
        args->hb_max_us = hb_max_us;
        args->hb_k_err = hb_k_err;
        args->hb_k_rate = hb_k_rate;
        args->hb_ema_a = hb_ema_a;
    }
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
    if (peak_memory_profile && !peak_gum_attach_guard_is_allocation_free()) {
        peak_attach_memory_guard_refused = TRUE;
        peak_memory_profile = FALSE;
        peak_report_capability_note_failed(PEAK_CAPABILITY_MEMORY);
        peak_report_snapshot_note_degraded(
            PEAK_PROFILER_DEGRADED_MEMORY_TRACKING,
            "Gum thread guard may allocate before it is set");
    }
#endif
    if (peak_memory_profile) {
        PeakMallocInterceptorAttachResult memory_attach_result =
            malloc_interceptor_attach();
        if (memory_attach_result != PEAK_MALLOC_ATTACH_OK) {
            peak_report_capability_note_failed(PEAK_CAPABILITY_MEMORY);
            peak_report_snapshot_note_degraded(
                PEAK_PROFILER_DEGRADED_MEMORY_TRACKING,
                memory_attach_result == PEAK_MALLOC_ATTACH_ROLLED_BACK
                    ? "memory interceptor installation rolled back safely"
                    : "memory tracking setup failed before installation");
            peak_memory_profile = false;
        } else {
            peak_report_capability_note_active(PEAK_CAPABILITY_MEMORY);
        }
    }
    if (peak_requested_work.cpu || jit_provider_active) {
        peak_general_listener_controller_start();
    }
#if !defined(__APPLE__)
    if (dynamic_attach_listener_ready) {
        dlopen_interceptor_enable_dynamic_attach();
        peak_report_capability_note_active(PEAK_CAPABILITY_DYNAMIC_DSO);
    }
#endif
    if (peak_requested_work.cpu && strict_mutation_active && heartbeat_time != 0)
        peak_start_heartbeat();

#ifdef PEAK_HAVE_FORK_PROFILE
    if (peak_requested_work.cpu) {
        profile_pid = atomic_load(&peak_runtime_owner_pid);
        if (pthread_atfork(NULL, NULL, peak_fork_profile_child) != 0)
            peak_log_warn("[peak] could not register fork child startup\n");
    }
#endif
    atomic_store_explicit(&peak_runtime_active, 1, memory_order_release);
    peak_runtime_activation_publish(PEAK_RUNTIME_ACTIVATION_ACTIVE);
}

#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
PEAK_API void
peak_mpi_init_completed(int result)
{
    if (result == MPI_SUCCESS) {
        peak_activate_runtime();
        if (peak_requested_work.cpu && enable_global_heartbeat && heartbeat_time)
            peak_mpi_active_clock_start(peak_main_time);
    } else if (atomic_load_explicit(&peak_runtime_activation_state,
                                    memory_order_acquire) ==
               PEAK_RUNTIME_ACTIVATION_READY) {
        peak_log_warn(
            "[peak] MPI initialization failed while runtime activation was "
            "deferred; falling back to immediate non-MPI activation\n");
        found_MPI = 0;
        peak_detach_controller_configure_mpi_process(FALSE);
        peak_activate_runtime();
    }
}
#endif

static gulong
peak_parse_max_num_threads(void)
{
    const char* value = getenv(PEAK_MAX_NUM_THREADS_ENV);
    long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    gulong default_value = 2;
    PeakEnvUnsignedSchema schema;
    unsigned long long parsed;

    if (online_cpus > 0) {
        if ((unsigned long)online_cpus > PEAK_MAX_NUM_THREADS_LIMIT / 2UL) {
            default_value = PEAK_MAX_NUM_THREADS_LIMIT;
        } else {
            default_value = (gulong)online_cpus * 2UL;
        }
    }

    if (value == NULL) {
        return default_value;
    }
    schema = (PeakEnvUnsignedSchema){
        PEAK_MAX_NUM_THREADS_ENV, "thread slots", default_value,
        0, G_MAXULONG, true, &peak_max_num_threads_warning_emitted,
        true,
    };
    if (!peak_parse_env_unsigned_checked(&schema, &parsed)) {
        return (gulong)peak_parse_env_unsigned(&schema);
    }
    if (parsed == 0) {
        if (__atomic_exchange_n(&peak_max_num_threads_warning_emitted.emitted,
                                1,
                                __ATOMIC_RELAXED) == 0) {
            peak_log_warn("[peak] %s=0 is unsafe; using 1\n",
                          PEAK_MAX_NUM_THREADS_ENV);
        }
        return 1;
    }
    if (parsed > PEAK_MAX_NUM_THREADS_LIMIT) {
        if (__atomic_exchange_n(&peak_max_num_threads_warning_emitted.emitted,
                                1,
                                __ATOMIC_RELAXED) == 0) {
            peak_log_warn("[peak] %s=%s exceeds supported capacity %lu; clamping\n",
                          PEAK_MAX_NUM_THREADS_ENV,
                          value,
                          PEAK_MAX_NUM_THREADS_LIMIT);
        }
        return PEAK_MAX_NUM_THREADS_LIMIT;
    }
    return (gulong)parsed;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
/* Deliberately re-read the environment so table-driven tests can exercise the
 * parser without reinitializing the full preload runtime. */
PEAK_API gulong
peak_test_parse_max_num_threads(void)
{
    return peak_parse_max_num_threads();
}

PEAK_API uint32_t
peak_test_capability_failed_mask(void)
{
    return peak_report_capability_manifest().failed;
}

PEAK_API int
peak_test_runtime_active(void)
{
    return atomic_load_explicit(&peak_runtime_active,
                                memory_order_acquire);
}

PEAK_API int
peak_test_heartbeat_started(void)
{
    return atomic_load_explicit(&peak_heartbeat_started,
                                memory_order_acquire);
}
#endif

static size_t
peak_parse_cpu_targets(char*** targets)
{
    size_t count = parse_env_w_delim(PEAK_TARGET_ENV, PEAK_TARGET_DELIM, targets);
    count += load_profiling_symbols(PEAK_TARGET_FILE_ENV, targets, count);
    count += load_symbols_from_array(PEAK_TARGET_GROUP_ENV, targets, count);
    return count;
}

static size_t
peak_parse_gpu_targets(char*** targets, size_t* file_count_out)
{
    size_t count = parse_env_w_delim(PEAK_GPU_TARGET_ENV, PEAK_TARGET_DELIM, targets);
    size_t file_count = load_profiling_symbols(PEAK_GPU_TARGET_FILE_ENV, targets, count);
    if (file_count_out != NULL)
        *file_count_out = file_count;
    return count + file_count;
}

void peak_init()
{
    peak_output_identity_initialize();
    PeakRuntimeNumericConfig numeric_config;
    PeakEnvUnsignedSchema activation_wait_timeout_schema = {
        PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS_ENV,
        "milliseconds",
        PEAK_RUNTIME_ACTIVATION_WAIT_TIMEOUT_MS_DEFAULT,
        1,
        UINT_MAX,
        false,
        &peak_runtime_activation_timeout_warning_emitted,
        false,
    };

    peak_log_configure();
    peak_runtime_activation_wait_timeout_ms = (unsigned int)
        peak_parse_env_unsigned(&activation_wait_timeout_schema);
    peak_max_num_threads = peak_parse_max_num_threads();
#ifndef PEAK_ATTACH_RUNTIME
    peak_hook_address_count = peak_parse_cpu_targets(&peak_hook_strings);
    peak_gpu_hook_address_count = peak_parse_gpu_targets(&peak_gpu_hook_strings, NULL);
#endif
    peak_hook_address_count = peak_deduplicate_target_names(
        peak_hook_strings,
        peak_hook_address_count);
    numeric_config = peak_parse_runtime_numeric_config();
    peak_detach_cost = numeric_config.detach_cost;
    peak_gpu_monitor_all = parse_env_to_bool(PEAK_GPU_MONITOR_ALL);
    peak_truncate_function_name = parse_env_to_bool(PEAK_NAME_TRUNCATE);
    heartbeat_time = numeric_config.heartbeat_interval_us;
    check_interval = numeric_config.hibernation_cycle;
    target_profile_ratio = numeric_config.target_overhead_ratio;
    global_target_ratio = numeric_config.global_overhead_ratio;
    peak_global_detach_factor = numeric_config.global_detach_factor;
    peak_global_reattach_factor = numeric_config.global_reattach_factor;
    enable_per_target_heartbeat = parse_env_to_bool(PEAK_ENABLE_PER_TARGET_HEARTBEAT_ENV);
    const char* enable_global_heartbeat_env =
        getenv(PEAK_ENABLE_GLOBAL_HEARTBEAT_ENV);
    enable_global_heartbeat =
        (enable_global_heartbeat_env == NULL) ||
        parse_env_to_bool(PEAK_ENABLE_GLOBAL_HEARTBEAT_ENV);
    const char* enable_reattach_env = getenv(PEAK_ENABLE_REATTACH_ENV);
    enable_reattach =
        (enable_reattach_env == NULL) || parse_env_to_bool(PEAK_ENABLE_REATTACH_ENV);
    sig_stop_ack_wait_interval = numeric_config.pause_timeout_ns;
    sig_cont_wait_interval = numeric_config.sig_cont_timeout_ns;
    hb_min_us = numeric_config.heartbeat_min_us;
    hb_max_us = numeric_config.heartbeat_max_us;
    hb_k_err = numeric_config.heartbeat_error_gain;
    hb_k_rate = numeric_config.heartbeat_rate_gain;
    hb_ema_a = numeric_config.heartbeat_ema_alpha;
    peak_memory_profile = parse_env_to_bool(PEAK_MEMORY_PROFILE);
    peak_memory_track_all = parse_env_to_bool(PEAK_MEMORY_TRACK_ALL);
    peak_requested_work.cpu = peak_hook_address_count > 0;
    peak_requested_work.gpu =
        peak_gpu_hook_address_count > 0 || peak_gpu_monitor_all;
    peak_requested_work.memory = peak_memory_profile;
    peak_requested_work.jit = peak_jit_provider_requested();
    peak_freeze_capability_requests();
    peak_disable_uncompiled_requested_work();

    gboolean has_requested_work = peak_has_requested_work();
    peak_set_process_requests_work(has_requested_work);
    if (!has_requested_work) {
        return;
    }
    {
        int force_log_output_failure = 0;
#ifdef PEAK_ENABLE_TEST_HOOKS
        force_log_output_failure =
            getenv("PEAK_TEST_FAIL_LOG_DESCRIPTOR_DUP") != NULL;
#endif
        peak_log_initialize_output(force_log_output_failure);
    }
    /*
     * Publish process ownership before READY can be inherited across fork().
     * A child must never wait for a parent thread that was activating PEAK.
     */
    atomic_store_explicit(&peak_runtime_owner_pid,
                          getpid(),
                          memory_order_release);

#ifdef HAVE_MPI
#ifdef PEAK_ATTACH_RUNTIME
    /* MPI may have initialized long before injection, including singleton
     * launches without rank environment variables. Query its actual state. */
    int attached_mpi_initialized = 0, attached_mpi_finalized = 0;
    found_MPI = MPI_Initialized(&attached_mpi_initialized) == MPI_SUCCESS &&
        MPI_Finalized(&attached_mpi_finalized) == MPI_SUCCESS &&
        attached_mpi_initialized && !attached_mpi_finalized;
#else
    found_MPI = check_MPI();
#endif
    if (found_MPI) {
        int is_parent_MPI = check_parent_process();
        if (is_parent_MPI > 0) {
            found_MPI = 0;
        }
    }
#ifdef PEAK_ATTACH_RUNTIME
    /* ELF MPI_Init interposers cannot be installed retroactively. Attached
     * activation is immediate after the entrypoint's MPI lifecycle check. */
    gboolean activate_post_mpi_init = FALSE;
#else
    gboolean activate_post_mpi_init =
        peak_mpi_activation_policy_post_init();
#endif
    /*
     * An explicit post-init policy is authoritative even for singleton MPI
     * launches whose runtime provides none of the rank environment variables
     * used by check_MPI(). Programs without a traditional interposable
     * MPI_Init* lifecycle must leave the default immediate policy selected.
     */
    if (activate_post_mpi_init) {
        found_MPI = 1;
    }
    peak_requested_output_aggregation =
        found_MPI ? peak_output_aggregation_mode()
                  : PEAK_OUTPUT_AGGREGATION_LOCAL;
    peak_detach_controller_configure_mpi_process(found_MPI != 0);
#else
    peak_requested_output_aggregation = PEAK_OUTPUT_AGGREGATION_LOCAL;
    peak_detach_controller_configure_mpi_process(FALSE);
#endif
    peak_report_capability_note_requested(
        peak_output_capability(peak_requested_output_aggregation));
    atomic_store_explicit(&peak_runtime_activation_state,
                          PEAK_RUNTIME_ACTIVATION_READY,
                          memory_order_release);
#ifdef HAVE_MPI
    if (activate_post_mpi_init) {
        int initialized = 0;
        int query_result = MPI_Initialized(&initialized);

        if (query_result == MPI_SUCCESS && !initialized) {
            /*
             * A non-Gum PMPI_Init* interposer calls peak_mpi_init_completed()
             * after the real runtime returns. This opt-in policy intentionally
             * omits pre-MPI profiling so there are no Gum mutations, module
             * ownership/pinning, controller threads, or heartbeat until then.
             */
            return;
        }
        if (query_result != MPI_SUCCESS) {
            peak_log_warn(
                "[peak] MPI_Initialized failed under %s=post-init; using "
                "immediate activation\n",
                PEAK_MPI_ACTIVATION_POLICY_ENV);
        }
    }
#endif
    peak_activate_runtime();
}

#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
static int
peak_mpi_runtime_allows_collectives(void)
{
    int initialized = 0;
    int finalized = 0;

    MPI_Initialized(&initialized);
    MPI_Finalized(&finalized);
    return initialized && !finalized;
}

#endif

static void
peak_fini_impl(bool on_controller_thread, size_t timing_slot)
{
#ifndef PEAK_HAVE_FORK_PROFILE
    (void)timing_slot;
#endif
#ifdef PEAK_HAVE_FORK_PROFILE
    /* Finalization has claimed peak_fini_state. Wait for any fork snapshot
     * admitted before that claim before releasing its runtime resources. */
    if (peak_requested_work.cpu) {
        peak_general_listener_controller_lock();
        peak_general_listener_controller_unlock();
    }
#endif
    double peak_runtime_start_time = peak_main_time;

#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
    int mpi_finalize_path =
        found_MPI && mpi_interceptor_finalize_path_active();
    if (mpi_finalize_path) {
        peak_general_listener_suspend_callbacks();
    }
#endif

    if (atomic_load_explicit(&peak_heartbeat_started, memory_order_acquire)) {
        pthread_mutex_lock(&heartbeat_mutex);
        atomic_store(&heartbeat_running, false);
        pthread_cond_signal(&heartbeat_cond);
        pthread_mutex_unlock(&heartbeat_mutex);
        pthread_join(heartbeat_thread, NULL);
        atomic_store_explicit(&peak_heartbeat_started, 0, memory_order_release);
        if (args) {
            g_free(args);
            args = NULL;
        }
    }

#if defined(GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION) && \
    GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION >= 2
    /*
     * The module-sync worker may emit Gum registry notifications that acquire
     * interceptor state. Stop it before controller/listener teardown starts
     * taking those locks in the opposite order.
     */
    gum_interceptor_peak_quiesce_deferred_module_sync();
#endif

    if (!on_controller_thread)
        peak_general_listener_controller_stop();
    if (peak_runtime_start_time > 0.0) {
        peak_main_time = peak_second() - peak_runtime_start_time;
    }
    peak_general_listener_freeze_final_report_snapshot();
    if (heartbeat_overhead) {
        g_free(heartbeat_overhead);
        heartbeat_overhead = NULL;
    }
#ifdef PEAK_HAVE_FORK_PROFILE
    /* A forked worker has its own CPU profile, but cannot finalize the
     * parent's MPI communicator, module loader or other process services. */
    if (peak_output_identity_is_fork_child()) {
        peak_general_listener_suspend_callbacks();
        peak_general_listener_print_fork_child(timing_slot);
        return;
    }
#endif
    if (peak_requested_work.jit) {
        peak_jit_provider_disable();
    }
#if !defined(__APPLE__)
    if (
#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
        !mpi_finalize_path &&
#endif
        peak_memory_profile) {
        malloc_interceptor_detach();
    }
#endif
    gboolean dlopen_shutdown_flushed = TRUE;
#if defined(__APPLE__)
    /*
     * Darwin runtime dynamic attach is unsupported, so no loader listener,
     * dlclose guard, ownership thread, or queue was installed.
     */
#else
#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
    if (mpi_finalize_path) {
        /*
         * PMPI_Finalize may load DSOs after PEAK writes its report. Keep the
         * Gum listener physically pinned, but close admission and drain every
         * callback before report metadata is released.
         */
        dlopen_shutdown_flushed =
            dlopen_interceptor_shutdown_dynamic_attach();
    } else
#endif
    {
        dlopen_shutdown_flushed = dlopen_interceptor_dettach();
    }
#endif
    if (!dlopen_shutdown_flushed) {
        g_printerr("[peak] Skipping remaining PEAK teardown because dlopen listener teardown was not proven safe\n");
        return;
    }
#if defined(HAVE_MPI) && !defined(PEAK_ATTACH_RUNTIME)
    uint64_t published_exit_status =
        atomic_load_explicit(&peak_exit_status, memory_order_acquire);
    int exit_status_known =
        (published_exit_status & PEAK_EXIT_STATUS_VALID) != 0;
    int exit_status = (int)(int32_t)(uint32_t)published_exit_status;
    int abnormal_exit = exit_status_known && exit_status != 0;
    PeakOutputAggregationMode aggregation_mode =
        found_MPI ? peak_requested_output_aggregation
                  : PEAK_OUTPUT_AGGREGATION_LOCAL;
    int local_requested_mpi_finalize =
        mpi_interceptor_finalize_was_requested();
    int mpi_collectives_failed_closed =
        peak_mpi_teardown_collectives_failed_closed();
    gboolean report_write_succeeded = FALSE;
    gboolean used_mpi_aggregation = FALSE;
    int report_published = 0;
    PeakOutputAggregationMode output_mode = PEAK_OUTPUT_AGGREGATION_LOCAL;
    int mpi_log_rank = 1;

    /*
     * Rank-local and strict socket output do not need MPI. Publish their
     * immutable snapshots before any MPI teardown proof, then combine finalize
     * participation with the long post-publication release gate. Error exits
     * and a previously poisoned collective path also publish local evidence
     * without touching MPI. The MPI backend keeps its existing proof-first
     * ordering.
     */
    int publish_before_finalize_proof =
        mpi_finalize_path &&
        (aggregation_mode != PEAK_OUTPUT_AGGREGATION_MPI ||
         abnormal_exit ||
         mpi_collectives_failed_closed);
    if (publish_before_finalize_proof) {
        long env_rank = -1;
        long env_size = -1;
        if (peak_general_listener_mpi_env_rank_size(&env_rank, &env_size)) {
            (void)env_size;
            mpi_log_rank = env_rank == 0;
        }

        output_mode =
            aggregation_mode == PEAK_OUTPUT_AGGREGATION_SOCKET &&
            !abnormal_exit &&
            !mpi_collectives_failed_closed ?
                PEAK_OUTPUT_AGGREGATION_SOCKET :
                PEAK_OUTPUT_AGGREGATION_LOCAL;
        if (found_MPI && abnormal_exit &&
            local_requested_mpi_finalize && mpi_log_rank) {
            g_printerr("[peak] PMPI_Finalize was requested before nonzero exit status %d; skipping aggregate output\n",
                       exit_status);
        } else if (found_MPI &&
                   output_mode == PEAK_OUTPUT_AGGREGATION_SOCKET &&
                   mpi_log_rank) {
            peak_log_info("[peak] Writing PEAK-owned socket-reduced output before MPI teardown coordination, MPI finalization, or process exit\n");
        } else if (found_MPI &&
                   aggregation_mode == PEAK_OUTPUT_AGGREGATION_LOCAL &&
                   mpi_log_rank) {
            peak_log_info("[peak] Aggregate output is disabled for strict teardown; writing rank-local output before MPI teardown coordination, MPI finalization, or process exit\n");
        } else if (found_MPI && mpi_collectives_failed_closed && mpi_log_rank) {
            g_printerr("[peak] PEAK MPI collective path was already failed closed; writing rank-local output without touching MPI again\n");
        }
        used_mpi_aggregation =
            peak_general_listener_print_with_mpi_job_policy(
                output_mode,
                TRUE,
                &report_write_succeeded,
                SIZE_MAX);
        report_published = 1;
    }

    /*
     * Error exits often happen while only a subset of ranks is unwinding, and
     * a failed-closed request may still own MPI buffers. Do not make any MPI
     * call in either case.
     */
    int mpi_runtime_can_collect =
        found_MPI &&
        !abnormal_exit &&
        !mpi_collectives_failed_closed &&
        peak_mpi_runtime_allows_collectives();
    if (mpi_runtime_can_collect) {
        int mpi_rank = 0;
        MPI_Comm_rank(MPI_COMM_WORLD, &mpi_rank);
        mpi_log_rank = mpi_rank == 0;
    }
    int all_ranks_requested_mpi_finalize = 0;
    int need_mpi_finalize_proof =
        mpi_finalize_path ||
        (aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI &&
         local_requested_mpi_finalize);
    if (need_mpi_finalize_proof &&
        mpi_runtime_can_collect &&
        !abnormal_exit &&
        !publish_before_finalize_proof) {
        all_ranks_requested_mpi_finalize =
            peak_mpi_teardown_all_ranks_requested_finalize(
                local_requested_mpi_finalize ? 1 : 0);
    }
    mpi_collectives_failed_closed =
        peak_mpi_teardown_collectives_failed_closed();
    int use_mpi_collective_output =
        !report_published &&
        aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI &&
        mpi_runtime_can_collect &&
        !abnormal_exit &&
        !mpi_collectives_failed_closed &&
        all_ranks_requested_mpi_finalize;
    int use_socket_output =
        !report_published &&
        aggregation_mode == PEAK_OUTPUT_AGGREGATION_SOCKET &&
        !abnormal_exit &&
        !mpi_collectives_failed_closed;
    if (!report_published) {
        output_mode =
            use_mpi_collective_output ? PEAK_OUTPUT_AGGREGATION_MPI :
            use_socket_output ? PEAK_OUTPUT_AGGREGATION_SOCKET :
            PEAK_OUTPUT_AGGREGATION_LOCAL;
    }
    int report_release_gate_allowed =
        mpi_finalize_path &&
        mpi_runtime_can_collect &&
        !abnormal_exit &&
        !mpi_collectives_failed_closed &&
        (publish_before_finalize_proof ||
         all_ranks_requested_mpi_finalize);
    int real_mpi_finalize_config_allowed =
        report_release_gate_allowed ?
            peak_mpi_real_finalize_config_allowed() : 0;
    int allow_real_mpi_finalize = 0;
    if (!report_published) {
        if (found_MPI && abnormal_exit &&
            local_requested_mpi_finalize && mpi_log_rank) {
            g_printerr("[peak] PMPI_Finalize was requested before nonzero exit status %d; skipping aggregate output\n",
                       exit_status);
        } else if (found_MPI && use_mpi_collective_output && mpi_log_rank) {
            peak_log_info("[peak] PMPI_Finalize was observed on every rank; writing MPI-reduced output before MPI finalization or process exit\n");
        } else if (found_MPI && use_socket_output && mpi_log_rank) {
            peak_log_info("[peak] Writing PEAK-owned socket-reduced output before MPI finalization or process exit\n");
        } else if (found_MPI &&
                   aggregation_mode == PEAK_OUTPUT_AGGREGATION_LOCAL &&
                   mpi_log_rank) {
            peak_log_info("[peak] Aggregate output is disabled for strict teardown; writing rank-local output before MPI finalization or process exit\n");
        } else if (found_MPI &&
                   aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI &&
                   !local_requested_mpi_finalize &&
                   mpi_log_rank) {
            g_printerr("[peak] PMPI_Finalize was not observed on every rank; writing rank-local output before process exit\n");
        } else if (found_MPI && !mpi_runtime_can_collect && mpi_log_rank) {
            g_printerr("[peak] MPI runtime is not in an output-safe state; writing rank-local output before process exit\n");
        } else if (found_MPI && mpi_collectives_failed_closed && mpi_log_rank) {
            g_printerr("[peak] PEAK MPI collective proof failed or timed out; writing rank-local output without touching MPI again\n");
        } else if (found_MPI &&
                   aggregation_mode == PEAK_OUTPUT_AGGREGATION_MPI &&
                   !all_ranks_requested_mpi_finalize &&
                   mpi_log_rank) {
            g_printerr("[peak] PMPI_Finalize was not observed on every rank; writing rank-local output before process exit\n");
        } else if (found_MPI &&
                   output_mode == PEAK_OUTPUT_AGGREGATION_LOCAL &&
                   mpi_log_rank) {
            g_printerr("[peak] Aggregate output was not proven safe; writing rank-local output before process exit\n");
        }
        used_mpi_aggregation =
            peak_general_listener_print_with_mpi_job_policy(
                output_mode,
                found_MPI ? TRUE : FALSE,
                &report_write_succeeded,
                SIZE_MAX);
        report_published = 1;
    }
    /*
     * Keep this check adjacent to PEAK output. If the payload reducer started
     * a nonblocking collective and then failed or timed out, the request has no
     * portable cancellation path. From this point onward PEAK must not return
     * to the real finalizer or issue any other MPI teardown calls.
     */
    int mpi_reducer_failed_closed =
        found_MPI && peak_general_listener_mpi_reducer_failed_closed();
    if (mpi_reducer_failed_closed) {
        peak_mpi_teardown_collectives_mark_failed_closed();
        if (mpi_log_rank) {
            g_printerr("[peak] MPI output reducer failed or timed out; skipping real PMPI_Finalize and avoiding further MPI teardown calls\n");
        }
    }
    #ifdef HAVE_CUDA
    if (peak_requested_work.gpu) {
        cuda_interceptor_print_with_mpi_job_policy(
            (mpi_reducer_failed_closed ||
             (output_mode == PEAK_OUTPUT_AGGREGATION_MPI &&
              !used_mpi_aggregation)) ?
                PEAK_OUTPUT_AGGREGATION_LOCAL : output_mode,
            found_MPI ? TRUE : FALSE);
        mpi_reducer_failed_closed = found_MPI &&
            peak_general_listener_mpi_reducer_failed_closed();
        if (mpi_reducer_failed_closed) {
            peak_mpi_teardown_collectives_mark_failed_closed();
            if (mpi_log_rank) {
                g_printerr("[peak] CUDA MPI reducer failed or timed out; skipping real PMPI_Finalize\n");
            }
        }
        errno = 0;
        if (peak_log_flush() != 0) {
            report_write_succeeded = FALSE;
            peak_log_warn("[peak] failed to flush the complete CUDA report: %s\n",
                          strerror(errno != 0 ? errno : EIO));
        }
        if (!mpi_finalize_path) {
            cuda_interceptor_dettach();
        }
    }
    #else
        (void)used_mpi_aggregation;
    #endif
    bool all_reports_succeeded = false;
    bool all_real_mpi_finalize_config_allowed = false;
    int report_release_protocol_completed = 0;
    if (report_release_gate_allowed && !mpi_reducer_failed_closed) {
        if (publish_before_finalize_proof) {
            bool all_requested_finalize = false;
            /*
             * output_mode records the attempted publication transport and
             * remains SOCKET if that backend waited and then fell back local.
             * Do not use the later use_socket_output eligibility boolean: it
             * is false after early publication and would lose the socket
             * R+2T arrival budget on exactly that fallback path.
             */
            PeakReportTimeoutBudget timeout_budget =
                peak_general_listener_report_timeout_budget();
            unsigned int publication_timeout_minimum_ms =
                output_mode == PEAK_OUTPUT_AGGREGATION_SOCKET
                    ? timeout_budget
                          .socket_combined_release_minimum_ms
                    : 0U;

            report_release_protocol_completed =
                peak_mpi_teardown_complete_post_publication_release(
                    local_requested_mpi_finalize ? 1 : 0,
                    report_write_succeeded ? 1 : 0,
                    real_mpi_finalize_config_allowed ? 1 : 0,
                    publication_timeout_minimum_ms,
                    &all_requested_finalize,
                    &all_reports_succeeded,
                    &all_real_mpi_finalize_config_allowed);
            all_ranks_requested_mpi_finalize =
                all_requested_finalize ? 1 : 0;
        } else {
            report_release_protocol_completed =
                peak_mpi_teardown_complete_report_release(
                    report_write_succeeded ? 1 : 0,
                    real_mpi_finalize_config_allowed ? 1 : 0,
                    &all_reports_succeeded,
                    &all_real_mpi_finalize_config_allowed);
        }
        if (mpi_log_rank) {
            if (report_release_protocol_completed) {
                if (publish_before_finalize_proof) {
                    peak_log_info("[peak] All-rank report publication release completed: all_reports_succeeded=%d all_real_finalize_allowed=%d all_requested_finalize=%d (combined finalize/report gate)\n",
                                  all_reports_succeeded ? 1 : 0,
                                  all_real_mpi_finalize_config_allowed ? 1 : 0,
                                  all_ranks_requested_mpi_finalize);
                } else {
                    peak_log_info("[peak] All-rank report publication release completed: all_reports_succeeded=%d all_real_finalize_allowed=%d\n",
                                  all_reports_succeeded ? 1 : 0,
                                  all_real_mpi_finalize_config_allowed ? 1 : 0);
                }
            } else {
                g_printerr("[peak] All-rank report publication release failed; skipping real PMPI_Finalize and avoiding later MPI teardown calls\n");
            }
        }
    }
    int base_real_mpi_finalize_allowed =
        report_release_gate_allowed &&
        all_ranks_requested_mpi_finalize;
    allow_real_mpi_finalize =
        base_real_mpi_finalize_allowed &&
        report_release_protocol_completed &&
        all_real_mpi_finalize_config_allowed;
    if (found_MPI && mpi_finalize_path) {
        mpi_interceptor_set_real_finalize_allowed(allow_real_mpi_finalize);
        if (mpi_log_rank) {
            if (report_release_protocol_completed &&
                all_reports_succeeded) {
                peak_log_report("[peak] PEAK output is complete; report publication and release succeeded\n");
            }
            if (allow_real_mpi_finalize) {
                if (all_reports_succeeded) {
                    peak_log_info("[peak] Returning to real PMPI_Finalize after successful PEAK report release\n");
                } else {
                    g_printerr("[peak] PEAK report publication failed on at least one rank; returning to real PMPI_Finalize for clean MPI teardown\n");
                }
            } else if (mpi_reducer_failed_closed) {
                g_printerr("[peak] PEAK output reducer did not complete cleanly; skipping real PMPI_Finalize\n");
            } else if (!base_real_mpi_finalize_allowed) {
                g_printerr("[peak] Real PMPI_Finalize is not proven all-rank safe; skipping real MPI finalizer\n");
            } else if (!report_release_protocol_completed) {
                g_printerr("[peak] Real PMPI_Finalize is not safe after report-release protocol failure; skipping real MPI finalizer\n");
            } else if (!real_mpi_finalize_config_allowed) {
                g_printerr("[peak] PEAK report release succeeded; skipping real PMPI_Finalize because PEAK_MPI_REAL_FINALIZE=0\n");
            } else if (!all_real_mpi_finalize_config_allowed) {
                g_printerr("[peak] At least one rank disabled real PMPI_Finalize by runtime or environment policy; all ranks are skipping it\n");
            }
        }
    }
    if (found_MPI && !mpi_finalize_path && !local_requested_mpi_finalize) {
        mpi_interceptor_dettach(0);
    }
    if (found_MPI && (mpi_finalize_path || local_requested_mpi_finalize)) {
        if (mpi_log_rank) {
            if (mpi_finalize_path) {
                peak_log_info("[peak] Leaving PEAK target hooks pinned and restoring support wrappers before application PMPI_Finalize\n");
            } else {
                peak_log_info("[peak] Leaving PEAK target hooks pinned after application PMPI_Finalize to avoid post-finalize helper-backed Gum teardown\n");
            }
        }
#if !defined(__APPLE__)
        if (!pthread_listener_dettach()) {
            g_printerr("[peak] Leaving pthread listener bookkeeping allocated before application PMPI_Finalize\n");
        }
#endif
        peak_log_shutdown();
        return;
    }
#else
#ifdef HAVE_MPI
    /* A PID attachment makes no guarantees about participation by peer ranks. */
    (void)peak_general_listener_print_with_mpi_job_policy(
        PEAK_OUTPUT_AGGREGATION_LOCAL, found_MPI != 0, NULL, SIZE_MAX);
#else
    (void)peak_general_listener_print(0, NULL);
#endif
    #ifdef HAVE_CUDA
    if (peak_requested_work.gpu) {
    cuda_interceptor_print_with_mpi_job_policy(
        PEAK_OUTPUT_AGGREGATION_LOCAL,
#ifdef HAVE_MPI
        found_MPI != 0);
#else
        FALSE);
#endif
        cuda_interceptor_dettach();
    }
    #endif
#endif
    gboolean general_listener_shutdown_flushed = peak_general_listener_dettach();
#if defined(__APPLE__) || defined(PEAK_ATTACH_RUNTIME)
    (void)general_listener_shutdown_flushed;
    peak_log_info("[peak] Resident process-exit teardown leaves Gum support hook state alive\n");
    peak_log_shutdown();
    return;
#else
    if (general_listener_shutdown_flushed) {
        dlopen_interceptor_release_retained_dynamic_handles();
    }
    if (general_listener_shutdown_flushed) {
        if (!pthread_listener_dettach()) {
            g_printerr("[peak] Leaving pthread listener bookkeeping allocated for in-flight callbacks\n");
        }
    } else {
        g_printerr("[peak] Skipping pthread listener cleanup because general listener teardown is still reachable\n");
    }
    free_parsed_result(peak_hook_strings, peak_hook_address_count);
    if (general_listener_shutdown_flushed) {
        g_free(peak_need_detach);
        g_free(peak_detached);
    } else {
        g_printerr("[peak] Leaving general listener bookkeeping allocated for in-flight callbacks\n");
    }
    peak_log_shutdown();
#endif
}

void peak_fini()
{
    int expected = PEAK_FINI_NOT_STARTED;
    int saved_cancel_state;
    gboolean checkpoint_gate_unlock_failed;
    PeakRuntimeActivationState activation_state;

    if (peak_runtime_is_fork_child()) {
        return;
    }
    activation_state = peak_runtime_close_activation_for_teardown();
    if (atomic_load_explicit(&peak_runtime_active, memory_order_acquire) == 0) {
        int warning_expected = 0;

        if (activation_state == PEAK_RUNTIME_ACTIVATION_CANCELED &&
            atomic_compare_exchange_strong_explicit(
                &peak_deferred_activation_warning_emitted,
                &warning_expected,
                1,
                memory_order_acq_rel,
                memory_order_acquire)) {
            peak_log_warn(
                "[peak] post-init activation was requested, but no "
                "interposed MPI_Init* completion was observed; no profile "
                "was collected\n");
        }
        return;
    }

    /* Initialize the shared completion protocol before any finalizer can
     * publish IN_PROGRESS, so followers never fall back to polling. */
    (void)peak_exec_checkpoint_gate_cond_is_ready();
    if (!peak_fini_cancellation_disable(&saved_cancel_state)) {
        peak_log_warn("[peak] Failed to protect finalization from cancellation; skipping PEAK teardown\n");
        return;
    }

    if (atomic_compare_exchange_strong_explicit(
            &peak_fini_state,
            &expected,
            PEAK_FINI_IN_PROGRESS,
            memory_order_acq_rel,
            memory_order_acquire)) {
        atomic_fetch_or_explicit(&peak_exec_checkpoint_gate,
                                 PEAK_EXEC_CHECKPOINT_GATE_CLOSING,
                                 memory_order_acq_rel);
        if (!peak_exec_checkpoint_wait_for_readers(
                &checkpoint_gate_unlock_failed)) {
            if (checkpoint_gate_unlock_failed) {
                peak_fini_publish_done_without_gate();
            } else {
                peak_fini_publish_done();
            }
            peak_fini_cancellation_restore(saved_cancel_state);
            return;
        }
        peak_fini_impl(false, SIZE_MAX);
        peak_fini_publish_done();
        peak_fini_cancellation_restore(saved_cancel_state);
        return;
    }

    peak_fini_wait_for_completion();
    peak_fini_cancellation_restore(saved_cancel_state);
}

PEAK_EXEC_API int
peak_runtime_is_active_for_checkpoint(void)
{
    return atomic_load_explicit(&peak_runtime_active,
                                memory_order_acquire) != 0 &&
           !peak_runtime_is_fork_child() &&
           atomic_load_explicit(&peak_fini_state,
                                memory_order_acquire) == PEAK_FINI_NOT_STARTED;
}

PEAK_EXEC_API int
peak_checkpoint_for_exec(const char* path, char* const argv[])
{
    int saved_errno = errno;
    unsigned long long checkpoint_index;
    gboolean wrote;

    (void)path;
    (void)argv;

    if (!peak_exec_checkpoint_enabled_at_startup() ||
        !peak_runtime_is_active_for_checkpoint()) {
        errno = saved_errno;
        return -1;
    }

    if (!peak_exec_checkpoint_reader_acquire()) {
        errno = saved_errno;
        return -1;
    }
#ifdef PEAK_ENABLE_TEST_HOOKS
    peak_test_checkpoint_reader_pause_after_acquire();
#endif
    if (!peak_runtime_is_active_for_checkpoint()) {
        peak_exec_checkpoint_reader_release();
        errno = saved_errno;
        return -1;
    }

    checkpoint_index =
        atomic_fetch_add_explicit(&peak_exec_checkpoint_counter,
                                  1,
                                  memory_order_acq_rel) + 1;
    wrote = peak_general_listener_checkpoint_for_exec(checkpoint_index);
    peak_exec_checkpoint_reader_release();
    errno = saved_errno;
    return wrote ? 0 : -1;
}

#if !defined(PEAK_ATTACH_RUNTIME)
#if defined(__APPLE__)
__attribute__((constructor)) static void
peak_macos_init(void)
{
    peak_init();
}

__attribute__((destructor)) static void
peak_macos_fini(void)
{
    peak_fini();
}
#elif defined(__ELF__)
typedef int (*main_fn)(int, char**, char**);
typedef int (*libc_start_main_fn)(main_fn, int, char**,
                                  int (*)(int, char**, char**),
                                  void (*)(void), void (*)(void), void*);

static main_fn real_main = NULL;
static libc_start_main_fn real___libc_start_main = NULL;

static gboolean
peak_should_wrap_main(int argc, char** argv)
{
    return peak_should_profile_command(argc, argv);
}

/* Original function pointer for exit(). */
static void (*original_exit)(int) = NULL;
#ifdef PEAK_HAVE_FORK_PROFILE
static void (*original_immediate_exit)(int);
#endif
static _Atomic int peak_exit_interposer_unavailable = 0;

static void
peak_resolve_real_exit(void)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    const char* forced_failure = getenv("PEAK_TEST_FAIL_EXIT_INTERPOSER_INSTALL");
    gboolean force_libc_fallback =
        forced_failure != NULL && forced_failure[0] != '\0';
#else
    gboolean force_libc_fallback = FALSE;
#endif

    if (original_exit == NULL && !force_libc_fallback) {
        original_exit = (void (*)(int))dlsym(RTLD_NEXT, "exit");
    }
    if (original_exit == NULL) {
        /* RTLD_NEXT normally finds libc.  Resolve libc explicitly as a
         * fail-open fallback when a loader namespace prevents that lookup. */
        void* libc = dlopen("libc.so.6", RTLD_NOW | RTLD_LOCAL);

        if (libc != NULL) {
            /* Keep this handle open: original_exit must remain valid. */
            original_exit = (void (*)(int))dlsym(libc, "exit");
        }
    }
    if (force_libc_fallback) {
        atomic_store_explicit(&peak_exit_interposer_unavailable,
                              1,
                              memory_order_release);
        return;
    }
    if (original_exit == NULL) {
        atomic_store_explicit(&peak_exit_interposer_unavailable,
                              1,
                              memory_order_release);
    }
}

static void
peak_publish_exit_status(int status)
{
    uint64_t expected = 0;
    uint64_t published = PEAK_EXIT_STATUS_VALID | (uint32_t)status;

    (void)atomic_compare_exchange_strong_explicit(
        &peak_exit_status,
        &expected,
        published,
        memory_order_release,
        memory_order_relaxed);
}

PEAK_API void
peak_exit(int status)
{
    PeakRuntimeActivationState activation_state;

    peak_resolve_real_exit();
    if (original_exit == NULL) {
        _exit(status);
    }
    if (atomic_load_explicit(&peak_exit_interposer_unavailable,
                             memory_order_acquire) != 0) {
        original_exit(status);
        __builtin_unreachable();
    }

    if (peak_runtime_is_fork_child()) {
        original_exit(status);
        __builtin_unreachable();
    }
    activation_state = peak_runtime_close_activation_for_teardown();

    if (activation_state != PEAK_RUNTIME_ACTIVATION_ACTIVE) {
        peak_fini();
        original_exit(status);
        __builtin_unreachable();
    }

    peak_publish_exit_status(status);
    peak_fini();

    /* Terminate through the original exit(). */
    original_exit(status);
    __builtin_unreachable();
}

PEAK_API void
exit(int status)
{
    peak_exit(status);
    __builtin_unreachable();
}

#ifdef PEAK_HAVE_FORK_PROFILE
static bool fork_has_detached_targets;
static _Atomic bool fork_child_started;
static _Atomic bool fork_child_watch_thread_exit;
enum {
    PEAK_CHILD_EXIT_IDLE,
    PEAK_CHILD_EXIT_REPORT_DONE,
    PEAK_CHILD_EXIT_SLOT_BASE,
};
static _Atomic int peak_child_exit_report;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && sizeof(_Atomic int) == 4 &&
               _Alignof(_Atomic int) >= 4,
               "immediate exit reporting requires an always lock-free futex word");
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2,
               "immediate exit reporting requires lock-free child startup state");

static void
peak_fork_request_immediate_exit_report(void)
{
    if (!atomic_load_explicit(&fork_child_started, memory_order_acquire) ||
        profile_pid != (pid_t)peak_exec_raw_syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0) ||
        pthread_listener_current_thread_excluded() ||
        atomic_load_explicit(&peak_fini_state, memory_order_acquire) != PEAK_FINI_NOT_STARTED)
        return;

    /* A signal may have interrupted a lock owner. Leave that state alone
     * and bound the reporting attempt even if the controller is stuck. */
    const struct timespec timeout = { .tv_nsec = 100000000L };
    size_t slot;
    int request = pthread_listener_current_thread_slot(&slot)
        ? (int)slot + PEAK_CHILD_EXIT_SLOT_BASE : INT_MAX;
    int expected = PEAK_CHILD_EXIT_IDLE;
    if (!atomic_compare_exchange_strong_explicit(
            &peak_child_exit_report, &expected, request,
            memory_order_release, memory_order_relaxed))
        return;
    peak_general_listener_controller_wake();

    (void)peak_exec_raw_syscall6(
        SYS_futex, (long)&peak_child_exit_report,
        FUTEX_WAIT_PRIVATE, request,
        (long)&timeout, 0, 0);
}

/* Immediate exit may be called by an application signal handler. */
PEAK_API void
_exit(int status)
{
    peak_fork_request_immediate_exit_report();
    if (original_immediate_exit != NULL)
        original_immediate_exit(status);
    for (;;)
        peak_exec_raw_syscall6(SYS_exit_group, status, 0, 0, 0, 0, 0);
}

PEAK_API void
_Exit(int status)
{
    _exit(status);
}

static void
peak_fork_profile_early_child(void)
{
    int saved_errno = errno;
    pid_t parent = profile_pid;
    profile_pid = (pid_t)peak_exec_raw_syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0);
    fork_child_started = false;
    atomic_store(&fork_child_watch_thread_exit, false);
    atomic_store(&peak_child_exit_report, PEAK_CHILD_EXIT_IDLE);
    atomic_store(&peak_heartbeat_started, 0);
    atomic_store(&peak_fini_state, PEAK_FINI_NOT_STARTED);
    double parent_start = peak_main_time;
    peak_main_time = peak_second();
    peak_output_identity_after_fork(parent, profile_pid, (uint64_t)(peak_main_time * 1e9));
#ifdef HAVE_MPI
    found_MPI = 0;
#endif
    if (pthread_listener_after_fork()) {
        fork_has_detached_targets = peak_general_listener_after_fork(peak_main_time - parent_start);
        peak_general_listener_note_runtime_start(peak_main_time);
    } else {
        profile_pid = 0;
        peak_general_listener_suspend_callbacks();
        atomic_store(&peak_runtime_active, 0);
    }
    errno = saved_errno;
}

/* Run after the inherited Gum and controller callbacks have finished.
 * No child checks are needed on the target entry path. */
static void
peak_fork_profile_child(void)
{
    if (fork_child_started || !peak_output_identity_is_fork_child() ||
        profile_pid != (pid_t)peak_exec_raw_syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0))
        return;
    int saved_errno = errno;
    peak_general_listener_child_trace();
    gboolean controller_started = peak_general_listener_controller_start();
    if (fork_has_detached_targets &&
        (!controller_started || !peak_general_listener_controller_drain(1000)))
        peak_log_warn("[peak] child started with pending target reattach requests\n");
    if (controller_started && args != NULL && heartbeat_time != 0)
        peak_start_heartbeat();
    fork_child_started = true;
    errno = saved_errno;
}

bool
peak_fork_report_immediate_exit(void)
{
    int request = atomic_load_explicit(&peak_child_exit_report, memory_order_acquire);
    if (request < PEAK_CHILD_EXIT_SLOT_BASE)
        return false;
    int expected = PEAK_FINI_NOT_STARTED;
    if (atomic_compare_exchange_strong(&peak_fini_state, &expected, PEAK_FINI_IN_PROGRESS)) {
        peak_fini_impl(true, (size_t)(request - PEAK_CHILD_EXIT_SLOT_BASE));
        atomic_store(&peak_fini_state, PEAK_FINI_DONE);
    }

    atomic_store_explicit(&peak_child_exit_report, PEAK_CHILD_EXIT_REPORT_DONE,
                          memory_order_release);
    (void)peak_exec_raw_syscall6(SYS_futex, (long)&peak_child_exit_report,
                                 FUTEX_WAKE_PRIVATE, INT_MAX, 0, 0, 0);
    return true;
}

void
peak_fork_watch_thread_exit(void)
{
    atomic_store_explicit(&fork_child_watch_thread_exit, true, memory_order_relaxed);
}

/* Linux keeps the thread-group leader as a zombie after pthread_exit().
 * The thread count includes that leader until the remaining threads exit. */
static int
peak_fork_application_threads_exited(void)
{
    int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char record[1024];
    ssize_t length;
    do {
        length = read(fd, record, sizeof(record) - 1);
    } while (length < 0 && errno == EINTR);
    close(fd);
    if (length <= 0)
        return -1;
    record[length] = '\0';

    /* comm (field 2) can contain spaces and parentheses. */
    const char* state = strrchr(record, ')');
    if (state == NULL || state[1] != ' ' || state[2] == '\0' || state[3] != ' ')
        return -1;
    state += 2;
    if (*state != 'Z' && *state != 'X')
        return 0;
    const char* count = state;
    for (unsigned int field = 3; field < 20; ++field) {
        count = strchr(count, ' ');
        if (count == NULL)
            return -1;
        ++count;
    }
    char* end;
    unsigned long threads = strtoul(count, &end, 10);
    if (end == count || *end != ' ')
        return -1;
    const unsigned long helpers = 1 +
        atomic_load_explicit(&peak_heartbeat_started, memory_order_acquire);
    return threads == helpers + 1;
}

bool
peak_fork_report_after_thread_exit(void)
{
    if (!atomic_load_explicit(&fork_child_watch_thread_exit, memory_order_relaxed) ||
        !atomic_load_explicit(&fork_child_started, memory_order_acquire))
        return false;
    int exited = peak_fork_application_threads_exited();
    if (exited == 0)
        return false;

    int expected = PEAK_FINI_NOT_STARTED;
    if (atomic_compare_exchange_strong(&peak_fini_state, &expected, PEAK_FINI_IN_PROGRESS)) {
        /* If procfs became unavailable, stop the helpers so they cannot
         * keep the process alive. Only the atomic counts are safe then. */
        peak_fini_impl(true, exited > 0 ? SIZE_MAX : SIZE_MAX - 1);
        atomic_store(&peak_fini_state, PEAK_FINI_DONE);
    }
    return true;
}

__attribute__((destructor)) static void
peak_fork_profile_finish(void)
{
    if (!peak_output_identity_is_fork_child() ||
        profile_pid != (pid_t)peak_exec_raw_syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0))
        return;
    int expected = PEAK_FINI_NOT_STARTED;
    if (!atomic_compare_exchange_strong(&peak_fini_state, &expected, PEAK_FINI_IN_PROGRESS))
        return;
    if (fork_child_started) {
        size_t slot;
        if (!pthread_listener_current_thread_slot(&slot))
            slot = SIZE_MAX - 1;
        peak_fini_impl(false, slot);
    }
    atomic_store(&peak_fini_state, PEAK_FINI_DONE);
}
#endif

#ifdef PEAK_HAVE_FORK_PROFILE
/* Register before forwarding the first application handler. Prepare runs
 * in reverse registration order, so Gum takes its locks after that handler. */
typedef void (*PeakAtforkCallback)(void);
typedef int (*PeakRegisterAtfork)(PeakAtforkCallback, PeakAtforkCallback,
                                   PeakAtforkCallback, void*);
extern void *__dso_handle;

static pthread_once_t peak_preload_atfork_once = PTHREAD_ONCE_INIT;
static PeakRegisterAtfork peak_real_register_atfork;
static int peak_preload_atfork_result = ENOSYS;
static _Atomic(PeakAtforkCallback) peak_gum_atfork_prepare;
static PeakAtforkCallback peak_gum_atfork_parent;
static PeakAtforkCallback peak_gum_atfork_child;

static _Atomic(PeakAtforkCallback) controller_prepare;
static PeakAtforkCallback controller_parent, controller_child;
static _Thread_local bool fork_controller_locked;
static _Thread_local bool fork_listener_locked;

__attribute__((visibility("hidden"))) void
peak_register_controller_fork(PeakAtforkCallback prepare, PeakAtforkCallback parent,
                              PeakAtforkCallback child)
{
    controller_parent = parent;
    controller_child = child;
    atomic_store_explicit(&controller_prepare, prepare, memory_order_release);
}

static void
peak_preload_prepare_fork(void)
{
    PeakAtforkCallback prepare =
        atomic_load_explicit(&peak_gum_atfork_prepare, memory_order_acquire);
    fork_listener_locked = atomic_load_explicit(&peak_runtime_active, memory_order_acquire) &&
        peak_requested_work.cpu && !pthread_listener_current_thread_excluded() &&
        atomic_load(&peak_fini_state) == PEAK_FINI_NOT_STARTED;
    if (fork_listener_locked) {
        fork_listener_locked = peak_general_listener_prepare_fork();
        if (fork_listener_locked && atomic_load(&peak_fini_state) != PEAK_FINI_NOT_STARTED) {
            peak_general_listener_parent_after_fork();
            fork_listener_locked = false;
        }
    }
    PeakAtforkCallback controller =
        atomic_load_explicit(&controller_prepare, memory_order_acquire);
    fork_controller_locked = controller != NULL;
    if (controller != NULL)
        controller();
    if (prepare != NULL)
        prepare();
}

static void
peak_preload_parent_after_fork(void)
{
    if (atomic_load_explicit(&peak_gum_atfork_prepare, memory_order_acquire) != NULL)
        peak_gum_atfork_parent();
    if (fork_controller_locked)
        controller_parent();
    if (fork_listener_locked) {
        peak_output_identity_note_fork_parent();
        peak_general_listener_parent_after_fork();
        fork_listener_locked = false;
    }
}

static void
peak_preload_child_after_fork(void)
{
    /* Switch inherited malloc hooks to forwarding before child callbacks
     * or runtime setup can touch the parent's shared event mapping. */
    malloc_interceptor_child_forward_only();
    if (atomic_load_explicit(&peak_gum_atfork_prepare, memory_order_acquire) != NULL) {
        peak_gum_atfork_child();
    }
    if (fork_controller_locked)
        controller_child();
    if (fork_listener_locked) {
        peak_fork_profile_early_child();
        fork_listener_locked = false;
    }
}

static void
peak_preload_register_atfork_once(void)
{
    peak_real_register_atfork = (PeakRegisterAtfork)dlsym(RTLD_NEXT, "__register_atfork");
    if (peak_real_register_atfork != NULL)
        peak_preload_atfork_result = peak_real_register_atfork(
            peak_preload_prepare_fork, peak_preload_parent_after_fork,
            peak_preload_child_after_fork, __dso_handle);
}

PEAK_API int
__register_atfork(PeakAtforkCallback prepare, PeakAtforkCallback parent,
                  PeakAtforkCallback child, void* dso_handle)
{
    pthread_once(&peak_preload_atfork_once, peak_preload_register_atfork_once);
    if (peak_real_register_atfork == NULL)
        return ENOSYS;
    return peak_real_register_atfork(prepare, parent, child, dso_handle);
}

__attribute__((visibility("hidden"))) int
peak_gum_register_preload_atfork(PeakAtforkCallback prepare, PeakAtforkCallback parent,
                                PeakAtforkCallback child)
{
    pthread_once(&peak_preload_atfork_once, peak_preload_register_atfork_once);
    if (peak_preload_atfork_result == 0) {
        peak_gum_atfork_parent = parent;
        peak_gum_atfork_child = child;
        atomic_store_explicit(&peak_gum_atfork_prepare, prepare, memory_order_release);
    }
    return peak_preload_atfork_result;
}
#endif

static int main_wrapper(int argc, char** argv, char** envp) {
    /* Initialize PEAK immediately before the application main(). */
    peak_init();

    int ret = real_main(argc, argv, envp);

    /*
     * Finalize before libc enters exit() and before the dynamic loader starts
     * running DSO finalizers. In particular, the Gum module-sync worker must
     * be joined while this thread is outside both an exit replacement and the
     * loader's teardown critical section. Publish the return status first so
     * MPI fail-closed handling observes nonzero returns just as it observes
     * explicit exit(status) calls.
     */
    peak_publish_exit_status(ret);
    peak_fini();

    return ret;
}

__attribute__((visibility("default")))
int __libc_start_main(main_fn main, int argc, char** argv,
                      int (*init)(int, char**, char**),
                      void (*fini)(void), void (*rtld_fini)(void), void* stack_end) {
    if (!real___libc_start_main) {
        real___libc_start_main = (libc_start_main_fn)dlsym(RTLD_NEXT, "__libc_start_main");
        if (!real___libc_start_main) {
            peak_log_warn("[peak] Error: dlsym failed to find __libc_start_main\n");
            _exit(1);
        }
    }
    peak_resolve_real_exit();
#ifdef PEAK_HAVE_FORK_PROFILE
    original_immediate_exit = (void (*)(int))dlsym(RTLD_NEXT, "_exit");
#endif

    /* Retain the application entry point for main_wrapper(). */
    real_main = main;

    /* Install main_wrapper() only when the command requests PEAK work. */
    int requested_work = peak_process_requests_work();
    if (atomic_load_explicit(&peak_exit_interposer_unavailable,
                             memory_order_acquire) != 0) {
        peak_report_snapshot_note_degraded(
            PEAK_PROFILER_DEGRADED_EXIT_INTERPOSER,
            "exit interposer installation unavailable");
    }
    /* A missing explicit-exit resolver does not prevent normal main-return
     * teardown, which remains safe and supplies the degraded report metadata. */
    gboolean should_wrap = peak_should_wrap_main(argc, argv) && requested_work;
    peak_set_process_profile_enabled(should_wrap);
    peak_set_process_requests_work(requested_work);
    if (should_wrap) {
        return real___libc_start_main(main_wrapper, argc, argv, init, fini, rtld_fini, stack_end);
    } else {
        return real___libc_start_main(main, argc, argv, init, fini, rtld_fini, stack_end);
    }
}
#else
#error Unsupported platform
#endif

#endif /* !PEAK_ATTACH_RUNTIME: process-startup interposition */

#ifdef PEAK_ATTACH_RUNTIME
/* The attached library stays resident for the process lifetime. Its normal
 * exit path uses exactly the same heartbeat shutdown, listener teardown and
 * report implementation as a preloaded runtime. */
static void
peak_attach_at_exit(void)
{
    peak_fini();
}

__attribute__((destructor)) static void
peak_attach_library_fini(void)
{
    peak_fini();
}

static _Atomic int peak_attach_gum_prepared;
static _Atomic int peak_attach_attempt_terminal;

int
peak_attach_runtime_attempt_is_terminal(void)
{
    return atomic_load_explicit(&peak_attach_attempt_terminal, memory_order_acquire);
}

int
peak_attach_runtime_prepare(void)
{
    if (atomic_load_explicit(&peak_attach_gum_prepared, memory_order_acquire))
        return 1;
#if defined(__APPLE__)
#if defined(PEAK_HAVE_GUM_DARWIN_PATCH_API) && \
    PEAK_GUM_DARWIN_STAGED_ATTACH_API_VERSION >= 1
    if (!peak_gum_darwin_staged_attach_supported())
        return -1;
#else
    return -1;
#endif
#endif
    /* The bundled GLib implementation requires Gum's embedded initialization
     * before GVariant/configuration APIs or GLib threading can be used. */
    if (!gum_interceptor_peak_unwind_lifecycle_init())
        return 0;
    gum_init_embedded();
    atomic_store_explicit(&peak_attach_gum_prepared, 1, memory_order_release);
    return 1;
}

int
peak_attach_runtime_start(char **message)
{
#if !defined(__linux__) && !defined(__APPLE__)
    *message = g_strdup("attach activation is supported on Linux and macOS");
    return 0;
#else
    const char *exec_error = peak_attach_exec_propagation_error(
        getenv("PEAK_EXEC_CHAIN"), getenv("PEAK_EXEC_CHECKPOINT"));
    if (exec_error != NULL) {
        *message = g_strdup(exec_error);
        return 0;
    }
#ifdef HAVE_MPI
    {
        int initialized = 0, finalized = 0;
        if (MPI_Initialized(&initialized) != MPI_SUCCESS ||
            MPI_Finalized(&finalized) != MPI_SUCCESS) {
            *message = g_strdup("cannot determine the existing MPI runtime lifecycle");
            return 0;
        }
        if (initialized && peak_output_aggregation_mode() !=
                           PEAK_OUTPUT_AGGREGATION_LOCAL) {
            *message = g_strdup("live MPI attach produces independent rank-local reports; select PEAK_OUTPUT_AGGREGATION=local");
            return 0;
        }
        if (!initialized &&
            (check_MPI() || peak_mpi_activation_policy_post_init())) {
            *message = g_strdup("late attach to an MPI process requires MPI_Init to have completed; attach after MPI_Init");
            return 0;
        }
        if (initialized && !finalized) {
            int provided = MPI_THREAD_SINGLE;

            if (MPI_Query_thread(&provided) != MPI_SUCCESS) {
                *message = g_strdup("cannot determine the existing MPI thread support level");
                return 0;
            }
            if (provided < MPI_THREAD_MULTIPLE) {
                *message = g_strdup("late attach to an active MPI runtime requires MPI_THREAD_MULTIPLE; initialize the application with MPI_Init_thread requesting MPI_THREAD_MULTIPLE and verify the provided level before attaching");
                return 0;
            }
        }
    }
#endif
    /* Validate configured target syntax before any Gum/bootstrap mutation.
     * Target resolution itself preserves PEAK's normal pending-DSO behavior. */
    char **configured_targets = NULL;
    size_t configured_count = peak_parse_cpu_targets(&configured_targets);
    for (size_t i = 0; i < configured_count; i++) {
        if (!peak_target_resolver_validate_selector(configured_targets[i])) {
            *message = g_strdup_printf("invalid PEAK target selector: %s",
                                       configured_targets[i]);
            free_parsed_result(configured_targets, configured_count);
            return 0;
        }
    }
    char **gpu_targets = NULL;
    size_t gpu_file_count;
    size_t gpu_count = peak_parse_gpu_targets(&gpu_targets, &gpu_file_count);
    PeakRequestedWork work = {
        .cpu = configured_count > 0,
        .gpu = gpu_count > 0 || parse_env_to_bool(PEAK_GPU_MONITOR_ALL),
        .memory = parse_env_to_bool(PEAK_MEMORY_PROFILE),
        .jit = peak_jit_provider_requested(),
    };
    PeakProfilerCapabilityManifest manifest = peak_build_capability_manifest(work);
    const uint32_t profiling_backends = PEAK_CAPABILITY_CPU_TARGET |
        PEAK_CAPABILITY_CUDA | PEAK_CAPABILITY_MEMORY | PEAK_CAPABILITY_JIT;
    const char* gpu_file = getenv(PEAK_GPU_TARGET_FILE_ENV);
    if (gpu_file != NULL && gpu_file[0] != '\0' && gpu_file_count == 0) {
        *message = g_strdup_printf("PEAK_GPU_TARGET_FILE has no readable GPU targets: %s",
                                   gpu_file);
    } else if ((manifest.requested & manifest.compiled & profiling_backends) == 0) {
        if (work.gpu)
            *message = g_strdup("requested CUDA backend is not compiled into this PEAK build");
        else if (work.memory)
            *message = g_strdup("requested memory backend is unavailable on this platform");
        else if (work.jit)
            *message = g_strdup("requested JIT backend is unavailable on this platform");
        else
            *message = g_strdup("no profiling work was requested; configure PEAK_TARGET or another supported profiling mode");
    }
    if (*message != NULL) {
        free_parsed_result(configured_targets, configured_count);
        free_parsed_result(gpu_targets, gpu_count);
        return 0;
    }
    /* From this boundary onward, runtime state, callbacks or exit handlers
     * can become consumers of the immutable config. Even a later failure is
     * terminal: neither configuration nor a partial runtime may be reused. */
    atomic_store_explicit(&peak_attach_attempt_terminal, 1, memory_order_release);
    /* Helper/control threads never contribute application statistics. */
    pthread_listener_exclude_current_thread();
    peak_set_process_profile_enabled(TRUE);
    if (atexit(peak_attach_at_exit) != 0) {
        free_parsed_result(configured_targets, configured_count);
        free_parsed_result(gpu_targets, gpu_count);
        *message = g_strdup("cannot register PEAK process-exit reporting");
        return 0;
    }
    /* Use the validated lists without reopening target files inside peak_init. */
    peak_hook_strings = configured_targets;
    peak_hook_address_count = configured_count;
    peak_gpu_hook_strings = gpu_targets;
    peak_gpu_hook_address_count = gpu_count;
    peak_init();
    if (atomic_load_explicit(&peak_runtime_active, memory_order_acquire) == 0) {
        *message = g_strdup("PEAK runtime activation failed or no profiling work was requested; inspect target stderr");
        return 0;
    }
#ifdef HAVE_MPI
    if (found_MPI) {
        peak_log_info("[peak] late MPI attach uses rank-local reporting and whole-wall heartbeat timing\n");
        if (parse_env_to_bool("PEAK_MPI_ACTIVE_CLOCK"))
            peak_log_warn("[peak] PEAK_MPI_ACTIVE_CLOCK is unavailable for live MPI attach\n");
    }
#endif
    PeakProfilerCapabilityManifest capabilities =
        peak_report_capability_manifest();
#if !defined(PEAK_HAVE_GUM_DARWIN_PATCH_API)
    if (peak_requested_work.cpu &&
        !(capabilities.active & PEAK_CAPABILITY_STRICT_MUTATION)) {
        *message = g_strdup("PEAK activated but strict hook mutation support is unavailable; overhead control cannot operate safely");
        return 0;
    }
#endif
    const size_t pending = (capabilities.active & PEAK_CAPABILITY_DYNAMIC_DSO)
        ? peak_attach_cpu_pending : 0;
    const uint32_t backend_mask = PEAK_CAPABILITY_MEMORY |
        PEAK_CAPABILITY_CUDA | PEAK_CAPABILITY_JIT;
    const gboolean collecting = peak_attach_cpu_installed != 0 ||
        (capabilities.active & backend_mask) != 0;
    const gboolean ready = collecting || pending != 0;

    GString *summary = g_string_new(collecting ? "PEAK profiling started" :
        pending != 0 ? "PEAK is waiting for pending CPU targets" :
        "PEAK could not start any requested profiling backend");
    if (peak_attach_cpu_total != 0) {
        g_string_append_printf(summary,
            ". CPU targets at startup: %zu installed, %zu pending, %zu skipped",
            peak_attach_cpu_installed, pending,
            peak_attach_cpu_total - peak_attach_cpu_installed - pending);
    }
    const struct {
        uint32_t flag;
        const char *name;
        const char *failure;
    } backends[] = {
        {PEAK_CAPABILITY_MEMORY, "memory", "allocator hook installation failed"},
        {PEAK_CAPABILITY_CUDA, "CUDA", "CUDA interception unavailable"},
        {PEAK_CAPABILITY_JIT, "JIT", "JIT provider unavailable"},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(backends); i++) {
        const uint32_t flag = backends[i].flag;
        if (!(capabilities.requested & flag))
            continue;
        if (capabilities.active & flag) {
            g_string_append_printf(summary, ". %s enabled%s", backends[i].name,
                capabilities.partial & flag ? " (partial coverage)" : "");
        } else {
            const char* failure = capabilities.compiled & flag
                ? backends[i].failure : "unavailable in this build";
#if defined(__linux__) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
            if (flag == PEAK_CAPABILITY_MEMORY && peak_attach_memory_guard_refused)
                failure = "Gum thread guard may allocate before it is set";
#endif
            g_string_append_printf(summary, ". %s not enabled (%s)",
                backends[i].name, failure);
        }
    }
    const char *output_prefix = getenv("PEAK_STATSLOG_PATH");
    if (ready && (output_prefix == NULL || output_prefix[0] == '\0')) {
        g_string_append(summary,
            ". Default output prefix ./peak_statslog (target working directory)");
    }
    g_string_append(summary, ready
        ? ". PEAK writes its report at normal process exit"
        : ". See target stderr for activation details");
    *message = g_string_free(summary, FALSE);
    return ready;
#endif
}
#endif
