#define _GNU_SOURCE
#include <dlfcn.h>
#if defined(__linux__)
#include <link.h>
#endif

#include "general_listener.h"
#include "dlopen_interceptor.h"
#include "malloc_interceptor.h"
#include "detach_controller.h"
#include "pthread_listener.h"
#include "logging.h"
#include "internal/general_listener/attach_policy.h"
#include "internal/general_listener/fork_profile.h"
#include "internal/gum_module_mutation.h"
#include "internal/unsafe_gum_prologue.h"
#include "internal/target_resolver.h"
#include "utils/source_target.h"
#include "utils/target_selector_syntax.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

typedef int (*PeakDlcloseFunction)(void*);

typedef enum {
    PEAK_DLCLOSE_GUARD_INACTIVE = 0,
    PEAK_DLCLOSE_GUARD_ROUTED,
    PEAK_DLCLOSE_GUARD_REVERTING,
    PEAK_DLCLOSE_GUARD_REVERTED
} PeakDlcloseGuardRouteState;

#define PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY 256U
#define PEAK_DLOPEN_DYNAMIC_ATTACH_DRAIN_BUDGET 64U
#define PEAK_DLOPEN_SHUTDOWN_DRAIN_TIMEOUT_MS 5000L
#define PEAK_DLOPEN_PREPARE_RETRY_ATTEMPTS 50U
#define PEAK_DLOPEN_PREPARE_RETRY_SLEEP_NS 1000000L

#undef g_printerr
#define g_printerr(...) peak_log_warn(__VA_ARGS__)

static GumInterceptor* dlopen_interceptor;
static GumInvocationListener* dlopen_listener;
static gboolean* dlopen_fftw_scope_targets = NULL;
static size_t dlopen_fftw_scope_target_count = 0;
static _Atomic size_t dlopen_unresolved_fftw_count = 0;
static _Atomic gboolean dlopen_may_have_unresolved_non_fftw = FALSE;
static _Atomic pid_t dlopen_listener_owner_pid = 0;
static _Atomic pid_t dlclose_guard_owner_pid = 0;
extern GumInterceptor* interceptor;
extern GumInvocationListener** array_listener;
extern gpointer* hook_address;
static gpointer* dlopen_hook_address = NULL;
static gpointer dlclose_hook_address = NULL;
static PeakDlcloseFunction original_dlclose = NULL;
static PeakDlcloseFunction restored_dlclose = NULL;
static gboolean dlopen_listener_attached = FALSE;
static gboolean dlclose_guard_replaced = FALSE;
static _Atomic PeakDlcloseGuardRouteState dlclose_guard_route_state =
    PEAK_DLCLOSE_GUARD_INACTIVE;
static _Atomic pid_t dlclose_guard_install_pid = 0;
extern size_t peak_hook_address_count;
extern char** peak_hook_strings;
extern char** peak_demangled_strings;

typedef enum {
    PEAK_DLOPEN_CONTROLLER_CLOSED = 0,
    PEAK_DLOPEN_CONTROLLER_OPEN,
    PEAK_DLOPEN_CONTROLLER_SHUTTING_DOWN
} PeakDlopenControllerState;

typedef enum {
    PEAK_DLOPEN_ATTACH_ALL = 0,
    PEAK_DLOPEN_ATTACH_FFTW_ONLY,
    PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY
} PeakDlopenAttachScope;

typedef enum {
    PEAK_DLOPEN_REQUEST_EMPTY = 0,
    PEAK_DLOPEN_REQUEST_BORROWED,
    PEAK_DLOPEN_REQUEST_PINNING,
    PEAK_DLOPEN_REQUEST_READY,
    PEAK_DLOPEN_REQUEST_PIN_FAILED
} PeakDlopenRequestState;

typedef struct {
    void* handle;
    char* filename;
    int binding_flags;
    PeakDlopenAttachScope scope;
    gpointer module_token;
    gpointer source_handle_token;
    uint64_t ownership_ticket;
    size_t discovery_cursor;
    PeakDlopenRequestState state;
    gboolean handle_owned;
    gboolean reference_transferred;
    gboolean handle_retained;
} PeakDlopenDynamicAttachRequest;

typedef struct {
    const char* name;
    gpointer address;
    gpointer memory_range_start;
    gsize memory_range_size;
    char* demangled;
    gboolean selector_applicable;
    gboolean ordinary_symbol_fallback;
    gboolean owned_selector;
    gboolean terminal;
} PeakDlopenResolvedTarget;

typedef struct {
    GumInvocationListener* listener;
    char* demangled_name;
    PeakGumTargetAttachPlan attach_plan;
} PeakDlopenAttachCandidate;

#ifdef PEAK_ENABLE_TEST_HOOKS
static char peak_dlopen_test_retry_handle_marker;
static char peak_dlopen_test_retained_handle_marker;
#define PEAK_DLOPEN_TEST_RETRY_HANDLE \
    ((void*)&peak_dlopen_test_retry_handle_marker)
#define PEAK_DLOPEN_TEST_RETAINED_HANDLE \
    ((void*)&peak_dlopen_test_retained_handle_marker)
#endif

typedef enum {
    PEAK_DLOPEN_ATTACH_DONE = 0,
    PEAK_DLOPEN_ATTACH_RETRY
} PeakDlopenAttachResult;

static pthread_mutex_t dynamic_attach_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dynamic_attach_gate_cond = PTHREAD_COND_INITIALIZER;
static PeakDlopenControllerState dynamic_attach_state = PEAK_DLOPEN_CONTROLLER_CLOSED;
static pthread_t dynamic_attach_ownership_thread;
static gboolean dynamic_attach_ownership_thread_started = FALSE;
static gboolean dynamic_attach_ownership_thread_running = FALSE;
static gboolean dynamic_attach_ownership_thread_ready = FALSE;
static unsigned int active_dynamic_attach_count = 0;
static unsigned int active_dlopen_callback_count = 0;
static gboolean dynamic_attach_drain_active = FALSE;
static PeakDlopenDynamicAttachRequest dynamic_attach_queue[PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY];
static size_t dynamic_attach_queue_head = 0;
static size_t dynamic_attach_queue_tail = 0;
static size_t dynamic_attach_queue_length = 0;
static GPtrArray* dynamic_attach_retained_handles = NULL;
static GHashTable* dlopen_completed_fftw_modules = NULL;
static __thread gboolean dynamic_attach_drain_reentrant = FALSE;
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
static gboolean startup_reconcile_collecting;
static GArray* startup_reconcile_requests;
#endif
static __thread gboolean dynamic_attach_internal_dlclose = FALSE;
static unsigned long long dynamic_attach_enqueue_count = 0;
static unsigned long long dynamic_attach_drain_count = 0;
static unsigned long long dynamic_attach_requeue_count = 0;
static unsigned long long dynamic_attach_drop_full_count = 0;
static unsigned long long dynamic_attach_drop_closed_count = 0;
static unsigned long long dynamic_attach_drop_noload_count = 0;
static unsigned long long dynamic_attach_drop_requeue_count = 0;
static unsigned long long dynamic_attach_partial_success_count = 0;
static unsigned long long dynamic_attach_retained_handle_count = 0;
static uint64_t dynamic_attach_next_ownership_ticket = 1;
static _Atomic size_t dynamic_attach_pending_ownership_count = 0;
static _Atomic size_t active_dlclose_guard_count = 0;
static size_t dynamic_attach_queue_max_depth = 0;
static gsize dlopen_runtime_config_initialized = 0;
static gboolean configured_dlopen_debug_enabled = FALSE;
static gboolean configured_cxx_symbol_scan_enabled = FALSE;
static gchar* configured_dlopen_trace_path = NULL;
#ifdef PEAK_ENABLE_TEST_HOOKS
static gboolean dynamic_attach_test_manual_drain = FALSE;
static __thread gboolean dynamic_attach_test_explicit_drain = FALSE;
static pthread_mutex_t dynamic_attach_test_callback_mutex =
    PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dynamic_attach_test_callback_cond =
    PTHREAD_COND_INITIALIZER;
static gboolean dynamic_attach_test_hold_callback = FALSE;
static gboolean dynamic_attach_test_callback_is_waiting = FALSE;
static gboolean dynamic_attach_test_hold_drain = FALSE;
static gboolean dynamic_attach_test_drain_is_waiting = FALSE;
static gboolean dynamic_attach_test_callback_waiting_for_drain = FALSE;
static gboolean dynamic_attach_test_hold_ownership = FALSE;
static gboolean dynamic_attach_test_ownership_is_waiting = FALSE;
static gboolean dynamic_attach_test_hold_ownership_pin = FALSE;
static gboolean dynamic_attach_test_ownership_pin_is_waiting = FALSE;
static gboolean dynamic_attach_test_hold_dlclose_guard = FALSE;
static gboolean dynamic_attach_test_dlclose_guard_is_waiting = FALSE;
static _Atomic unsigned long long dynamic_attach_test_deferred_module_sync_drains = 0;
static _Atomic unsigned long long dynamic_attach_test_selector_resolver_batches = 0;
#endif

static gboolean
dlopen_interceptor_parse_truthy(const char* value)
{
    return value != NULL &&
           (g_ascii_strcasecmp(value, "1") == 0 ||
            g_ascii_strcasecmp(value, "true") == 0 ||
            g_ascii_strcasecmp(value, "yes") == 0 ||
            g_ascii_strcasecmp(value, "on") == 0);
}

static void
dlopen_interceptor_init_runtime_config_once(void)
{
    const char* trace_path = g_getenv("PEAK_DLOPEN_TRACE_PATH");

    configured_dlopen_debug_enabled =
        dlopen_interceptor_parse_truthy(g_getenv("PEAK_DLOPEN_DEBUG"));
    configured_cxx_symbol_scan_enabled =
        dlopen_interceptor_parse_truthy(g_getenv("PEAK_ENABLE_CXX_SYMBOL_SCAN"));
    if (trace_path != NULL && trace_path[0] != '\0') {
        configured_dlopen_trace_path = g_strdup(trace_path);
    }
}

static void
dlopen_interceptor_init_runtime_config(void)
{
    if (g_once_init_enter(&dlopen_runtime_config_initialized)) {
        dlopen_interceptor_init_runtime_config_once();
        g_once_init_leave(&dlopen_runtime_config_initialized, 1);
    }
}

static gboolean
dlopen_interceptor_debug_enabled(void)
{
    return configured_dlopen_debug_enabled;
}

typedef struct {
    size_t fftw;
    size_t non_fftw;
} PeakDlopenUnresolvedCounts;

static gboolean
dlopen_interceptor_is_fftw_group_symbol(const char* name)
{
    if (name == NULL) {
        return FALSE;
    }

    for (size_t i = 0; i < source_count_FFTW; i++) {
        if (strcmp(name, source_target_array_FFTW[i]) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean
dlopen_interceptor_target_is_unresolved_unlocked(size_t index);

static void
dlopen_interceptor_reset_fftw_target_scope(void)
{
    g_free(dlopen_fftw_scope_targets);
    dlopen_fftw_scope_targets = NULL;
    dlopen_fftw_scope_target_count = 0;
    atomic_store_explicit(&dlopen_unresolved_fftw_count,
                          0,
                          memory_order_relaxed);
    atomic_store_explicit(&dlopen_may_have_unresolved_non_fftw,
                          FALSE,
                          memory_order_relaxed);
}

static void
dlopen_interceptor_initialize_fftw_target_scope(void)
{
    dlopen_interceptor_reset_fftw_target_scope();

    dlopen_fftw_scope_target_count = peak_hook_address_count;
    dlopen_fftw_scope_targets =
        g_new0(gboolean, dlopen_fftw_scope_target_count);
    size_t unresolved_fftw = 0;
    size_t unresolved_non_fftw = 0;
    for (size_t i = 0; i < dlopen_fftw_scope_target_count; i++) {
        gboolean is_fftw =
            dlopen_interceptor_is_fftw_group_symbol(peak_hook_strings[i]);
        if (is_fftw) {
            dlopen_fftw_scope_targets[i] = TRUE;
        }
        if (dlopen_interceptor_target_is_unresolved_unlocked(i)) {
            if (is_fftw) {
                unresolved_fftw++;
            } else {
                unresolved_non_fftw++;
            }
        }
    }
    atomic_store_explicit(&dlopen_unresolved_fftw_count,
                          unresolved_fftw,
                          memory_order_relaxed);
    atomic_store_explicit(&dlopen_may_have_unresolved_non_fftw,
                          unresolved_non_fftw > 0,
                          memory_order_relaxed);
}

static gboolean
dlopen_interceptor_target_is_unresolved_unlocked(size_t index)
{
    const char* name;

    if (index >= peak_hook_address_count || hook_address[index] != NULL ||
        array_listener[index] != NULL || peak_hook_strings[index] == NULL ||
        peak_demangled_strings[index] != NULL) {
        return FALSE;
    }

    name = peak_hook_strings[index];
    return strcmp(name, "main") != 0 && strcmp(name, "dlopen") != 0;
}

static gboolean
dlopen_interceptor_target_matches_scope_unlocked(
    size_t index,
    PeakDlopenAttachScope scope)
{
    gboolean is_fftw =
        index < dlopen_fftw_scope_target_count &&
        dlopen_fftw_scope_targets != NULL &&
        dlopen_fftw_scope_targets[index];

    switch (scope) {
        case PEAK_DLOPEN_ATTACH_FFTW_ONLY:
            return is_fftw;
        case PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY:
            return !is_fftw;
        case PEAK_DLOPEN_ATTACH_ALL:
        default:
            return TRUE;
    }
}

static PeakDlopenUnresolvedCounts
dlopen_interceptor_unresolved_counts(void)
{
    return (PeakDlopenUnresolvedCounts) {
        .fftw = atomic_load_explicit(&dlopen_unresolved_fftw_count,
                                     memory_order_relaxed),
        .non_fftw = atomic_load_explicit(
            &dlopen_may_have_unresolved_non_fftw,
            memory_order_relaxed) ? 1 : 0
    };
}

static gboolean
dlopen_interceptor_fftw_module_scan_completed(gpointer module_token)
{
    gboolean completed = FALSE;

    if (module_token == NULL) {
        return FALSE;
    }

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dlopen_completed_fftw_modules != NULL) {
        completed = g_hash_table_contains(dlopen_completed_fftw_modules,
                                          module_token);
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return completed;
}

static void
dlopen_interceptor_refresh_unresolved_non_fftw_unlocked(void)
{
    gboolean unresolved_non_fftw = FALSE;

    for (size_t i = 0; i < peak_hook_address_count; i++) {
        if (dlopen_interceptor_target_is_unresolved_unlocked(i) &&
            dlopen_interceptor_target_matches_scope_unlocked(
                i,
                PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY)) {
            unresolved_non_fftw = TRUE;
            break;
        }
    }
    atomic_store_explicit(&dlopen_may_have_unresolved_non_fftw,
                          unresolved_non_fftw,
                          memory_order_relaxed);
}

static void
dlopen_interceptor_mark_target_resolved_unlocked(size_t hook_id)
{
    if (hook_id >= dlopen_fftw_scope_target_count) {
        return;
    }

    if (dlopen_fftw_scope_targets == NULL ||
        !dlopen_fftw_scope_targets[hook_id]) {
        return;
    }

    if (atomic_load_explicit(&dlopen_unresolved_fftw_count,
                             memory_order_relaxed) > 0) {
        atomic_fetch_sub_explicit(&dlopen_unresolved_fftw_count,
                                  1,
                                  memory_order_relaxed);
    }
}

static void
dlopen_interceptor_snapshot_counters(unsigned long long* enqueued,
                                     unsigned long long* drained,
                                     unsigned long long* requeued,
                                     unsigned long long* dropped_full,
                                     unsigned long long* dropped_closed,
                                     unsigned long long* dropped_noload,
                                     unsigned long long* dropped_requeue,
                                     unsigned long long* partial_success,
                                     unsigned long long* retained_handles,
                                     size_t* max_depth,
                                     size_t* queue_length,
                                     unsigned int* capacity,
                                     unsigned int* drain_budget)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    *enqueued = dynamic_attach_enqueue_count;
    *drained = dynamic_attach_drain_count;
    *requeued = dynamic_attach_requeue_count;
    *dropped_full = dynamic_attach_drop_full_count;
    *dropped_closed = dynamic_attach_drop_closed_count;
    *dropped_noload = dynamic_attach_drop_noload_count;
    *dropped_requeue = dynamic_attach_drop_requeue_count;
    *partial_success = dynamic_attach_partial_success_count;
    *retained_handles = dynamic_attach_retained_handle_count;
    *max_depth = dynamic_attach_queue_max_depth;
    *queue_length = dynamic_attach_queue_length;
    *capacity = PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    *drain_budget = PEAK_DLOPEN_DYNAMIC_ATTACH_DRAIN_BUDGET;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

void
dlopen_interceptor_get_dynamic_attach_diagnostics(
    PeakDlopenDynamicAttachDiagnostics* diagnostics)
{
    if (diagnostics == NULL) {
        return;
    }

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    diagnostics->enqueued = dynamic_attach_enqueue_count;
    diagnostics->drained = dynamic_attach_drain_count;
    diagnostics->requeued = dynamic_attach_requeue_count;
    diagnostics->dropped_full = dynamic_attach_drop_full_count;
    diagnostics->dropped_closed = dynamic_attach_drop_closed_count;
    diagnostics->dropped_noload = dynamic_attach_drop_noload_count;
    diagnostics->dropped_requeue = dynamic_attach_drop_requeue_count;
    diagnostics->partial_success = dynamic_attach_partial_success_count;
    diagnostics->retained_handles = dynamic_attach_retained_handle_count;
    diagnostics->max_depth = dynamic_attach_queue_max_depth;
    diagnostics->queue_length = dynamic_attach_queue_length;
    diagnostics->capacity = PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    diagnostics->drain_budget = PEAK_DLOPEN_DYNAMIC_ATTACH_DRAIN_BUDGET;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

static void
dlopen_interceptor_trace_counters(const char* event)
{
    const char* path = configured_dlopen_trace_path;
    gboolean debug = dlopen_interceptor_debug_enabled();
    unsigned long long enqueued;
    unsigned long long drained;
    unsigned long long requeued;
    unsigned long long dropped_full;
    unsigned long long dropped_closed;
    unsigned long long dropped_noload;
    unsigned long long dropped_requeue;
    unsigned long long partial_success;
    unsigned long long retained_handles;
    size_t max_depth;
    size_t queue_length;
    unsigned int capacity;
    unsigned int drain_budget;

    if ((path == NULL || path[0] == '\0') && !debug) {
        return;
    }

    dlopen_interceptor_snapshot_counters(&enqueued,
                                         &drained,
                                         &requeued,
                                         &dropped_full,
                                         &dropped_closed,
                                         &dropped_noload,
                                         &dropped_requeue,
                                         &partial_success,
                                         &retained_handles,
                                         &max_depth,
                                         &queue_length,
                                         &capacity,
                                         &drain_budget);

    if (path != NULL && path[0] != '\0') {
        FILE* fp = fopen(path, "a");
        if (fp != NULL) {
            fprintf(fp,
                    "%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%lu,%lu,%u,%u\n",
                    event != NULL ? event : "snapshot",
                    enqueued,
                    drained,
                    requeued,
                    dropped_full,
                    dropped_closed,
                    dropped_noload,
                    dropped_requeue,
                    partial_success,
                    retained_handles,
                    (unsigned long)max_depth,
                    (unsigned long)queue_length,
                    capacity,
                    drain_budget);
            fclose(fp);
        }
    }

    if (debug) {
        peak_log_debug("[peak] dlopen dynamic attach diagnostics event=%s enqueued=%llu drained=%llu requeued=%llu dropped_full=%llu dropped_closed=%llu dropped_noload=%llu dropped_requeue=%llu partial_success=%llu retained_handles=%llu max_depth=%lu queue_length=%lu capacity=%u drain_budget=%u\n",
                   event != NULL ? event : "snapshot",
                   enqueued,
                   drained,
                   requeued,
                   dropped_full,
                   dropped_closed,
                   dropped_noload,
                   dropped_requeue,
                   partial_success,
                   retained_handles,
                   (unsigned long)max_depth,
                   (unsigned long)queue_length,
                   capacity,
                   drain_budget);
    }
}

static gboolean
dlopen_interceptor_dynamic_attach_prepare_is_retryable(PeakDetachStatus status)
{
    switch (status) {
        case PEAK_DETACH_STATUS_TIMEOUT:
        case PEAK_DETACH_STATUS_CLASSIFY_FAILED:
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

static gboolean
dlopen_interceptor_revert_prepare_is_retryable(PeakDetachStatus status)
{
    return dlopen_interceptor_dynamic_attach_prepare_is_retryable(status) ||
           status == PEAK_DETACH_STATUS_PERMISSION_DENIED ||
           status == PEAK_DETACH_STATUS_ERROR;
}

static gboolean
dlopen_interceptor_prepare_hook_mutation_with_retry(
    const PeakDetachRequest* request,
    PeakDetachStatus* status_out)
{
    struct timespec retry_sleep = {
        .tv_sec = 0,
        .tv_nsec = PEAK_DLOPEN_PREPARE_RETRY_SLEEP_NS
    };

    for (unsigned int attempt = 0;
         attempt < PEAK_DLOPEN_PREPARE_RETRY_ATTEMPTS;
         attempt++) {
        PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;

        if (peak_detach_controller_prepare_hook_mutation(request, &status)) {
            if (status_out != NULL) {
                *status_out = status;
            }
            return TRUE;
        }
        if (status_out != NULL) {
            *status_out = status;
        }
        if (!dlopen_interceptor_revert_prepare_is_retryable(status)) {
            return FALSE;
        }

        nanosleep(&retry_sleep, NULL);
    }

    return FALSE;
}

static void
dlopen_interceptor_add_milliseconds(struct timespec* ts, long milliseconds)
{
    ts->tv_sec += milliseconds / 1000L;
    ts->tv_nsec += (milliseconds % 1000L) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static int
dlopen_interceptor_internal_dlclose(void* handle)
{
    gboolean previous_internal = dynamic_attach_internal_dlclose;
    int result;

    dynamic_attach_internal_dlclose = TRUE;
    if (original_dlclose != NULL) {
        result = original_dlclose(handle);
    } else {
        result = dlclose(handle);
    }
    dynamic_attach_internal_dlclose = previous_internal;
    return result;
}

static void
dlopen_interceptor_close_retained_handle(gpointer handle)
{
    if (handle != NULL) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        if (handle == PEAK_DLOPEN_TEST_RETAINED_HANDLE) {
            return;
        }
#endif
        (void)dlopen_interceptor_internal_dlclose(handle);
    }
}

static gboolean
dlopen_interceptor_queue_can_accept_unlocked(void)
{
    return dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN &&
           dynamic_attach_queue_length < PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
}

static PeakDlopenDynamicAttachRequest*
dlopen_interceptor_find_queued_request_unlocked(const char* filename,
                                                gpointer module_token)
{
    size_t index = dynamic_attach_queue_head;

    for (size_t offset = 0; offset < dynamic_attach_queue_length; offset++) {
        PeakDlopenDynamicAttachRequest* queued =
            &dynamic_attach_queue[index];

        if (queued->state == PEAK_DLOPEN_REQUEST_PIN_FAILED ||
            queued->state == PEAK_DLOPEN_REQUEST_EMPTY) {
            index =
                (index + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
            continue;
        }
        if (module_token != NULL) {
            if (queued->source_handle_token == module_token ||
                queued->module_token == module_token) {
                return queued;
            }
        } else if (queued->module_token == NULL &&
                   queued->filename != NULL &&
                   filename != NULL &&
                   strcmp(queued->filename, filename) == 0) {
            return queued;
        }
        index = (index + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    }
    return NULL;
}

static PeakDlopenDynamicAttachRequest*
dlopen_interceptor_find_ticket_unlocked(uint64_t ownership_ticket)
{
    size_t index = dynamic_attach_queue_head;

    if (ownership_ticket == 0) {
        return NULL;
    }
    for (size_t offset = 0; offset < dynamic_attach_queue_length; offset++) {
        PeakDlopenDynamicAttachRequest* queued =
            &dynamic_attach_queue[index];

        if (queued->ownership_ticket == ownership_ticket) {
            return queued;
        }
        index = (index + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    }
    return NULL;
}

static PeakDlopenDynamicAttachRequest*
dlopen_interceptor_find_borrowed_request_unlocked(void)
{
    size_t index = dynamic_attach_queue_head;

    for (size_t offset = 0; offset < dynamic_attach_queue_length; offset++) {
        PeakDlopenDynamicAttachRequest* queued =
            &dynamic_attach_queue[index];

        if (queued->state == PEAK_DLOPEN_REQUEST_BORROWED) {
            return queued;
        }
        index = (index + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    }
    return NULL;
}

static PeakDlopenDynamicAttachRequest*
dlopen_interceptor_find_pending_handle_unlocked(void* handle)
{
    size_t index = dynamic_attach_queue_head;

    for (size_t offset = 0; offset < dynamic_attach_queue_length; offset++) {
        PeakDlopenDynamicAttachRequest* queued =
            &dynamic_attach_queue[index];

        if ((queued->state == PEAK_DLOPEN_REQUEST_BORROWED ||
             (queued->state == PEAK_DLOPEN_REQUEST_PINNING &&
              !queued->reference_transferred)) &&
            queued->source_handle_token == handle) {
            return queued;
        }
        index = (index + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    }
    return NULL;
}

static void
dlopen_interceptor_resolve_pending_ownership_unlocked(
    PeakDlopenDynamicAttachRequest* request)
{
    if (request == NULL ||
        (request->state != PEAK_DLOPEN_REQUEST_BORROWED &&
         request->state != PEAK_DLOPEN_REQUEST_PINNING)) {
        return;
    }
    size_t pending =
        atomic_load_explicit(&dynamic_attach_pending_ownership_count,
                             memory_order_relaxed);
    if (pending > 0) {
        atomic_fetch_sub_explicit(&dynamic_attach_pending_ownership_count,
                                  1,
                                  memory_order_release);
    }
}

static uint64_t
dlopen_interceptor_next_ownership_ticket_unlocked(void)
{
    uint64_t ticket = dynamic_attach_next_ownership_ticket++;

    if (ticket == 0) {
        ticket = dynamic_attach_next_ownership_ticket++;
    }
    return ticket;
}

static int
dlopen_interceptor_guarded_dlclose(void* handle)
{
    PeakDlcloseFunction close_function;
    PeakDlcloseGuardRouteState route_state;
    pid_t install_pid;
    pid_t owner_pid;
    PeakDlopenDynamicAttachRequest* request;
    int result;
    int saved_errno;
    gboolean transferred = FALSE;

    /*
     * Count every routed invocation, including fast pass-through calls.
     * Teardown first reverts the target, then waits for this count before
     * flushing or releasing the Gum trampoline.
     */
    atomic_fetch_add_explicit(&active_dlclose_guard_count,
                              1,
                              memory_order_seq_cst);
    route_state =
        atomic_load_explicit(&dlclose_guard_route_state,
                             memory_order_seq_cst);
    if (route_state == PEAK_DLCLOSE_GUARD_REVERTED) {
        close_function = restored_dlclose;
        atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                                  1,
                                  memory_order_seq_cst);
        if (close_function == NULL) {
            errno = ENOSYS;
            return -1;
        }
        return close_function(handle);
    }

    close_function = original_dlclose;
    if (close_function == NULL) {
        atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                                  1,
                                  memory_order_seq_cst);
        errno = ENOSYS;
        return -1;
    }

    /*
     * A fork child owns a private copy of the still-valid trampoline and must
     * never wait for a parent-only route transition or touch inherited locks.
     */
    install_pid = atomic_load_explicit(&dlclose_guard_install_pid,
                                       memory_order_acquire);
    if (install_pid != 0 && getpid() != install_pid) {
        result = close_function(handle);
        atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                                  1,
                                  memory_order_seq_cst);
        return result;
    }

    if (route_state == PEAK_DLCLOSE_GUARD_REVERTING) {
        /*
         * Withdraw from the trampoline-reader count so teardown can revert.
         * If revert fails, ROUTED republishes the still-valid trampoline. If
         * it succeeds, call the restored public target directly.
         */
        atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                                  1,
                                  memory_order_seq_cst);
        do {
            sched_yield();
            route_state =
                atomic_load_explicit(&dlclose_guard_route_state,
                                     memory_order_seq_cst);
        } while (route_state == PEAK_DLCLOSE_GUARD_REVERTING);
        if (route_state == PEAK_DLCLOSE_GUARD_REVERTED) {
            close_function = restored_dlclose;
        }
        if (close_function == NULL) {
            errno = ENOSYS;
            return -1;
        }
        return close_function(handle);
    }

#ifdef PEAK_ENABLE_TEST_HOOKS
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    while (dynamic_attach_test_hold_dlclose_guard) {
        dynamic_attach_test_dlclose_guard_is_waiting = TRUE;
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
        pthread_cond_wait(&dynamic_attach_test_callback_cond,
                          &dynamic_attach_test_callback_mutex);
    }
    dynamic_attach_test_dlclose_guard_is_waiting = FALSE;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
#endif

    if (dynamic_attach_internal_dlclose) {
        result = close_function(handle);
        atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                                  1,
                                  memory_order_seq_cst);
        return result;
    }

    /*
     * Fork children must fail open without touching mutex state inherited
     * from a vanished parent thread. The parent keeps this PID published
     * through shutdown until every borrowed handoff has been resolved.
     */
    owner_pid = atomic_load_explicit(&dlclose_guard_owner_pid,
                                     memory_order_acquire);
    if (owner_pid == 0 ||
        atomic_load_explicit(&dynamic_attach_pending_ownership_count,
                             memory_order_acquire) == 0) {
        result = close_function(handle);
        atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                                  1,
                                  memory_order_seq_cst);
        return result;
    }

    saved_errno = errno;
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    request = dlopen_interceptor_find_pending_handle_unlocked(handle);
    if (request != NULL) {
        /*
         * Transfer the application's successful dlopen reference directly to
         * PEAK. Skipping this one real dlclose is reference-count equivalent
         * to acquiring a PEAK pin and then closing the application reference,
         * but requires no loader API and never waits for another thread.
         */
        if (request->state == PEAK_DLOPEN_REQUEST_BORROWED) {
            dlopen_interceptor_resolve_pending_ownership_unlocked(request);
            request->state = PEAK_DLOPEN_REQUEST_READY;
        } else {
            /*
             * The broker is already inside dlinfo/dlmopen. Keep the request
             * non-drainable until that access ends, but transfer the
             * application reference now so this close remains nonblocking.
             */
            request->reference_transferred = TRUE;
        }
        request->handle = handle;
        request->module_token = request->source_handle_token;
        request->handle_owned = TRUE;
        pthread_cond_broadcast(&dynamic_attach_gate_cond);
        transferred = TRUE;
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    if (transferred) {
        peak_general_listener_controller_wake();
        result = 0;
    } else {
        result = close_function(handle);
    }
    atomic_fetch_sub_explicit(&active_dlclose_guard_count,
                              1,
                              memory_order_seq_cst);
    if (transferred) {
        errno = saved_errno;
    }
    return result;
}

static void
dlopen_interceptor_merge_queued_request_unlocked(
    PeakDlopenDynamicAttachRequest* queued,
    int binding_flags,
    PeakDlopenAttachScope scope)
{
    if (queued->scope != scope) {
        /*
         * ALL is the union of the two narrower scopes.  This also preserves
         * an already-broader request when a later callback needs less work.
         */
        queued->scope = PEAK_DLOPEN_ATTACH_ALL;
    }
    if ((binding_flags & RTLD_NOW) != 0) {
        queued->binding_flags &= ~RTLD_LAZY;
        queued->binding_flags |= RTLD_NOW;
    }
}

static gboolean
dlopen_interceptor_begin_callback(void)
{
    gboolean admitted;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    while (dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN &&
           atomic_load_explicit(&dlopen_listener_owner_pid,
                                memory_order_acquire) != 0 &&
           dynamic_attach_drain_active) {
        /*
         * The controller may perform symbol lookup only while callback
         * admission is closed. Waiting here completes the barrier in the
         * reverse direction: a drain cannot overlap a newly arriving
         * application dlopen callback.
         */
#ifdef PEAK_ENABLE_TEST_HOOKS
        dynamic_attach_test_callback_waiting_for_drain = TRUE;
#endif
        pthread_cond_wait(&dynamic_attach_gate_cond,
                          &dynamic_attach_gate_mutex);
    }
#ifdef PEAK_ENABLE_TEST_HOOKS
    dynamic_attach_test_callback_waiting_for_drain = FALSE;
#endif
    admitted = dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN &&
        atomic_load_explicit(&dlopen_listener_owner_pid,
                             memory_order_acquire) != 0;
    if (admitted) {
        active_dlopen_callback_count++;
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return admitted;
}

static gboolean
dlopen_interceptor_end_callback(void)
{
    gboolean should_wake;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (active_dlopen_callback_count > 0) {
        active_dlopen_callback_count--;
    }
    should_wake =
        dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN &&
        active_dlopen_callback_count == 0 &&
        dynamic_attach_queue_length != 0;
    if (dynamic_attach_state != PEAK_DLOPEN_CONTROLLER_OPEN) {
        pthread_cond_broadcast(&dynamic_attach_gate_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return should_wake;
}

static unsigned int
dlopen_interceptor_active_callback_count(void)
{
    unsigned int count;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    count = active_dlopen_callback_count;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    return count;
}

static gboolean
dlopen_interceptor_wait_for_dynamic_attach_idle(void)
{
    struct timespec deadline;
    gboolean idle = TRUE;

    clock_gettime(CLOCK_REALTIME, &deadline);
    dlopen_interceptor_add_milliseconds(&deadline,
                                        PEAK_DLOPEN_SHUTDOWN_DRAIN_TIMEOUT_MS);

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    while (active_dynamic_attach_count > 0) {
        int wait_status =
            pthread_cond_timedwait(&dynamic_attach_gate_cond,
                                   &dynamic_attach_gate_mutex,
                                   &deadline);
        if (wait_status == ETIMEDOUT) {
            idle = FALSE;
            break;
        }
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    return idle;
}

static gboolean
dlopen_interceptor_wait_for_callbacks_idle(void)
{
    struct timespec deadline;
    gboolean idle = TRUE;

    clock_gettime(CLOCK_REALTIME, &deadline);
    dlopen_interceptor_add_milliseconds(&deadline,
                                        PEAK_DLOPEN_SHUTDOWN_DRAIN_TIMEOUT_MS);

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    while (active_dlopen_callback_count > 0) {
        int wait_status =
            pthread_cond_timedwait(&dynamic_attach_gate_cond,
                                   &dynamic_attach_gate_mutex,
                                   &deadline);
        if (wait_status == ETIMEDOUT) {
            idle = FALSE;
            break;
        }
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    return idle;
}

static gboolean
dlopen_interceptor_wait_for_pending_ownership_idle(void)
{
    struct timespec deadline;
    gboolean idle = TRUE;

    clock_gettime(CLOCK_REALTIME, &deadline);
    dlopen_interceptor_add_milliseconds(&deadline,
                                        PEAK_DLOPEN_SHUTDOWN_DRAIN_TIMEOUT_MS);

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    while (atomic_load_explicit(&dynamic_attach_pending_ownership_count,
                                memory_order_acquire) != 0) {
        int wait_status =
            pthread_cond_timedwait(&dynamic_attach_gate_cond,
                                   &dynamic_attach_gate_mutex,
                                   &deadline);
        if (wait_status == ETIMEDOUT) {
            idle = FALSE;
            break;
        }
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return idle;
}

static gboolean
dlopen_interceptor_wait_for_dlclose_guard_idle(void)
{
    struct timespec deadline;
    const struct timespec retry_sleep = {
        .tv_sec = 0,
        .tv_nsec = PEAK_DLOPEN_PREPARE_RETRY_SLEEP_NS
    };

    clock_gettime(CLOCK_MONOTONIC, &deadline);
    dlopen_interceptor_add_milliseconds(&deadline,
                                        PEAK_DLOPEN_SHUTDOWN_DRAIN_TIMEOUT_MS);
    while (atomic_load_explicit(&active_dlclose_guard_count,
                                memory_order_seq_cst) != 0) {
        struct timespec now;

        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec &&
             now.tv_nsec >= deadline.tv_nsec)) {
            return FALSE;
        }
        (void)nanosleep(&retry_sleep, NULL);
    }
    return TRUE;
}

static gboolean
dlopen_interceptor_revert_dlclose_guard(
    PeakDetachRequest* request,
    gboolean mutation_can_skip_stop,
    const char* finish_context,
    PeakDetachStatus* status_out)
{
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;

    if (request == NULL || !dlclose_guard_replaced) {
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_SAFE;
        }
        return TRUE;
    }

    atomic_store_explicit(&dlclose_guard_route_state,
                          PEAK_DLCLOSE_GUARD_REVERTING,
                          memory_order_seq_cst);
    if (!dlopen_interceptor_wait_for_dlclose_guard_idle()) {
        atomic_store_explicit(&dlclose_guard_route_state,
                              PEAK_DLCLOSE_GUARD_ROUTED,
                              memory_order_seq_cst);
        if (status_out != NULL) {
            *status_out = PEAK_DETACH_STATUS_TIMEOUT;
        }
        return FALSE;
    }

    peak_gum_module_mutation_begin();
    if (!mutation_can_skip_stop &&
        !dlopen_interceptor_prepare_hook_mutation_with_retry(request,
                                                             &status)) {
        peak_gum_module_mutation_end();
        atomic_store_explicit(&dlclose_guard_route_state,
                              PEAK_DLCLOSE_GUARD_ROUTED,
                              memory_order_seq_cst);
        if (status_out != NULL) {
            *status_out = status;
        }
        return FALSE;
    }

    gum_interceptor_begin_transaction(dlopen_interceptor);
    gum_interceptor_revert(dlopen_interceptor, dlclose_hook_address);
    gum_interceptor_end_transaction(dlopen_interceptor);
    if (!mutation_can_skip_stop &&
        !peak_detach_controller_finish_hook_mutation(request, &status)) {
        peak_detach_controller_abort_after_failed_finish(finish_context,
                                                        status);
    }
    peak_gum_module_mutation_end();

    dlclose_guard_replaced = FALSE;
    atomic_store_explicit(&dlclose_guard_route_state,
                          PEAK_DLCLOSE_GUARD_REVERTED,
                          memory_order_seq_cst);
    if (status_out != NULL) {
        *status_out = PEAK_DETACH_STATUS_SAFE;
    }
    return TRUE;
}

static void
dlopen_interceptor_retain_dynamic_handle(
    PeakDlopenDynamicAttachRequest* request,
    gboolean completed_fftw_scan)
{
    if (request == NULL || request->handle == NULL ||
        !request->handle_owned) {
        return;
    }

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (!request->handle_retained) {
        if (dynamic_attach_retained_handles == NULL) {
            dynamic_attach_retained_handles =
                g_ptr_array_new_with_free_func(
                    dlopen_interceptor_close_retained_handle);
        }
        g_ptr_array_add(dynamic_attach_retained_handles, request->handle);
        request->handle_retained = TRUE;
        dynamic_attach_retained_handle_count++;
    }
    if (completed_fftw_scan && request->module_token != NULL) {
        if (dlopen_completed_fftw_modules == NULL) {
            dlopen_completed_fftw_modules =
                g_hash_table_new(g_direct_hash, g_direct_equal);
        }
        g_hash_table_add(dlopen_completed_fftw_modules,
                         request->module_token);
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

#ifdef PEAK_ATTACH_RUNTIME
#if defined(__linux__)
typedef struct {
    const struct link_map* owner;
    guintptr address;
    guintptr start, end;
} PeakStartupExecutableSegment;

static int
dlopen_interceptor_find_startup_segment(struct dl_phdr_info* image,
                                        size_t size, void* data)
{
    (void)size;
    PeakStartupExecutableSegment* match = data;
    guintptr base = image->dlpi_addr;
    if (base != match->owner->l_addr)
        return 0;

    gboolean owner_matches = FALSE;
    guintptr start = 0, end = 0;
    for (size_t i = 0; i < image->dlpi_phnum; i++) {
        const ElfW(Phdr)* phdr = &image->dlpi_phdr[i];
        if (phdr->p_vaddr > G_MAXSIZE - base)
            continue;
        guintptr address = base + phdr->p_vaddr;
        if (phdr->p_type == PT_DYNAMIC &&
            address == (guintptr)match->owner->l_ld)
            owner_matches = TRUE;
        if (phdr->p_type == PT_LOAD && (phdr->p_flags & PF_X) != 0 &&
            phdr->p_memsz <= G_MAXSIZE - address &&
            match->address >= address && match->address < address + phdr->p_memsz) {
            start = address;
            end = address + phdr->p_memsz;
        }
    }
    if (!owner_matches || start == end)
        return 0;
    match->start = start;
    match->end = end;
    return 1;
}
#endif

static gboolean
dlopen_interceptor_pin_startup_target_impl(gpointer address,
    const char* expected_path, void** handle_out,
    PeakDlopenStartupPinCache* cache, PeakDlopenStartupPin* storage)
{
#if !defined(__linux__)
    (void)cache;
    (void)storage;
#endif
    *handle_out = NULL;
    GumModule* module = gum_process_find_module_by_address(
        GUM_ADDRESS(gum_strip_code_pointer(address)));
    if (module == NULL) {
        return FALSE;
    }
    GumAddress base = gum_module_get_range(module)->base_address;
    const char* path = gum_module_get_path(module);
    if (expected_path != NULL &&
        !peak_target_resolver_module_matches(expected_path, path)) {
        g_object_unref(module);
        return FALSE;
    }
    GumModule* main = gum_process_get_main_module();
    if (main != NULL && base == gum_module_get_range(main)->base_address) {
        g_object_unref(module);
        return TRUE;
    }

    void* handle = path != NULL ? dlopen(path, RTLD_LAZY | RTLD_NOLOAD) : NULL;
    gboolean matches = FALSE;
    if (handle != NULL) {
        Dl_info info;
#if defined(__linux__)
        struct link_map* actual = NULL;
        struct link_map* retained = NULL;
        matches = dladdr1(gum_strip_code_pointer(address), &info,
                          (void**)&actual, RTLD_DL_LINKMAP) != 0 &&
            dlinfo(handle, RTLD_DI_LINKMAP, &retained) == 0 &&
            actual == retained &&
            GUM_ADDRESS(info.dli_fbase) == base;
        if (matches && cache != NULL && retained != NULL) {
            /* Match the executable segment to this exact, still pinned image.
             * A Gum module's aggregate range may include unmapped gaps. */
            PeakStartupExecutableSegment segment = {
                .owner = retained,
                .address = (guintptr)gum_strip_code_pointer(address),
            };
            if (dl_iterate_phdr(dlopen_interceptor_find_startup_segment,
                                &segment) != 0) {
                g_clear_object(&cache->module);
                cache->module = g_object_ref(module);
                cache->start = segment.start;
                cache->end = segment.end;
                cache->pin = storage;
            }
        }
#else
        matches = dladdr(gum_strip_code_pointer(address), &info) != 0 &&
            GUM_ADDRESS(info.dli_fbase) == base &&
            info.dli_fname != NULL && strcmp(info.dli_fname, path) == 0;
#endif
    }
    g_object_unref(module);
    if (matches) {
        *handle_out = handle;
    } else if (handle != NULL) {
        (void)dlopen_interceptor_internal_dlclose(handle);
    }
    return matches;
}

gboolean
dlopen_interceptor_pin_startup_target(gpointer address, const char* expected_path,
                                      void** handle_out)
{
    return dlopen_interceptor_pin_startup_target_impl(
        address, expected_path, handle_out, NULL, NULL);
}

gboolean
dlopen_interceptor_pin_startup_target_cached(gpointer address,
    const char* expected_path, PeakDlopenStartupPin* storage,
    PeakDlopenStartupPinCache* cache)
{
#if defined(__linux__)
    guintptr pc = (guintptr)gum_strip_code_pointer(address);
    if (pc >= cache->start && pc < cache->end &&
        (expected_path == NULL || peak_target_resolver_module_matches(
            expected_path, gum_module_get_path(cache->module)))) {
        storage->owner = cache->pin;
        return TRUE;
    }
#endif
    gboolean valid = dlopen_interceptor_pin_startup_target_impl(
        address, expected_path, &storage->handle, cache, storage);
    storage->owner = storage->handle != NULL ? storage : NULL;
    return valid;
}

void
dlopen_interceptor_finish_startup_pin(void* handle, gboolean installed)
{
    if (handle == NULL) {
        return;
    }
    /* Startup finishes before the dynamic loader controller starts. */
    if (installed &&
        (dynamic_attach_retained_handles == NULL ||
         !g_ptr_array_find(dynamic_attach_retained_handles, handle, NULL))) {
        PeakDlopenDynamicAttachRequest request = {
            .handle = handle,
            .handle_owned = TRUE,
        };
        dlopen_interceptor_retain_dynamic_handle(&request, FALSE);
    } else {
        (void)dlopen_interceptor_internal_dlclose(handle);
    }
}

#endif

static gboolean
dlopen_interceptor_loaded_module_identity(void* handle,
                                          const char* fallback_filename,
                                          char** filename_out,
                                          gpointer* module_token_out,
                                          long* namespace_id_out)
{
    const char* identity = fallback_filename;
    gpointer module_token = NULL;
    size_t identity_length;

    if (handle == NULL || filename_out == NULL ||
        module_token_out == NULL || namespace_id_out == NULL) {
        return FALSE;
    }

#if defined(__linux__)
    struct link_map* module_map = NULL;
    Lmid_t namespace_id;

    if (dlinfo(handle, RTLD_DI_LINKMAP, &module_map) != 0 ||
        module_map == NULL ||
        dlinfo(handle, RTLD_DI_LMID, &namespace_id) != 0) {
        return FALSE;
    }
    if (module_map->l_name != NULL && module_map->l_name[0] != '\0') {
        identity = module_map->l_name;
    }
    module_token = module_map;
    *namespace_id_out = (long)namespace_id;
#else
    module_token = handle;
    *namespace_id_out = 0;
#endif

    if (identity == NULL || identity[0] == '\0') {
        return FALSE;
    }
    identity_length = strlen(identity);
    if (identity_length == G_MAXSIZE) {
        return FALSE;
    }
    *filename_out = g_try_malloc(identity_length + 1);
    if (*filename_out == NULL) {
        return FALSE;
    }
    memcpy(*filename_out, identity, identity_length + 1);
    *module_token_out = module_token;
    return TRUE;
}

static void*
dlopen_interceptor_pin_dynamic_handle_reference(
    void* application_handle,
    const char* fallback_filename,
    int binding_flags,
    char** filename_out,
    gpointer* module_token_out)
{
#ifdef RTLD_NOLOAD
    void* retained_handle = NULL;
    char* module_filename = NULL;
    gpointer module_token = NULL;
    long namespace_id;

    peak_general_listener_fast_ignore_current_thread();
    if (dlopen_interceptor != NULL) {
        gum_interceptor_ignore_current_thread(dlopen_interceptor);
    }
    if (!dlopen_interceptor_loaded_module_identity(
            application_handle,
            fallback_filename,
            &module_filename,
            &module_token,
            &namespace_id)) {
        if (dlopen_interceptor != NULL) {
            gum_interceptor_unignore_current_thread(dlopen_interceptor);
        }
        peak_general_listener_fast_unignore_current_thread();
        return NULL;
    }

#if defined(__linux__)
    retained_handle = dlmopen((Lmid_t)namespace_id,
                              module_filename,
                              binding_flags | RTLD_NOLOAD);
#else
    retained_handle = dlopen(module_filename,
                             binding_flags | RTLD_NOLOAD);
#endif

    if (retained_handle != NULL) {
        gpointer retained_token = NULL;
#if defined(__linux__)
        struct link_map* retained_map = NULL;

        if (dlinfo(retained_handle, RTLD_DI_LINKMAP, &retained_map) == 0) {
            retained_token = retained_map;
        }
#else
        retained_token = retained_handle;
#endif
        if (retained_token != module_token) {
            (void)dlopen_interceptor_internal_dlclose(retained_handle);
            retained_handle = NULL;
        }
    }
    if (dlopen_interceptor != NULL) {
        gum_interceptor_unignore_current_thread(dlopen_interceptor);
    }
    peak_general_listener_fast_unignore_current_thread();
    if (retained_handle == NULL) {
        g_free(module_filename);
        return NULL;
    }

    *filename_out = module_filename;
    *module_token_out = module_token;
    return retained_handle;
#else
    (void)application_handle;
    (void)fallback_filename;
    (void)binding_flags;
    (void)filename_out;
    (void)module_token_out;
    return NULL;
#endif
}

static gboolean
dlopen_interceptor_wait_for_owned_request(uint64_t ownership_ticket)
{
    gboolean owned = FALSE;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    for (;;) {
        PeakDlopenDynamicAttachRequest* request =
            dlopen_interceptor_find_ticket_unlocked(ownership_ticket);

        if (request == NULL) {
            break;
        }
        if (request->state == PEAK_DLOPEN_REQUEST_READY) {
            owned = request->handle_owned;
            break;
        }
        if (request->state == PEAK_DLOPEN_REQUEST_PIN_FAILED ||
            request->state == PEAK_DLOPEN_REQUEST_EMPTY) {
            break;
        }
        pthread_cond_wait(&dynamic_attach_gate_cond,
                          &dynamic_attach_gate_mutex);
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return owned;
}

static void
dlopen_interceptor_close_ownership_reference(void* handle)
{
    if (handle == NULL) {
        return;
    }

    peak_general_listener_fast_ignore_current_thread();
    if (dlopen_interceptor != NULL) {
        gum_interceptor_ignore_current_thread(dlopen_interceptor);
    }
    (void)dlopen_interceptor_internal_dlclose(handle);
    if (dlopen_interceptor != NULL) {
        gum_interceptor_unignore_current_thread(dlopen_interceptor);
    }
    peak_general_listener_fast_unignore_current_thread();
}

static void*
dlopen_interceptor_ownership_thread_main(void* user_data)
{
    (void)user_data;
    peak_general_listener_exclude_current_thread();
    (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_ownership_thread_ready = TRUE;
    pthread_cond_broadcast(&dynamic_attach_gate_cond);
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    for (;;) {
        PeakDlopenDynamicAttachRequest* queued;
        uint64_t ownership_ticket;
        void* application_handle;
        const char* fallback_filename;
        int binding_flags;
        void* retained_handle;
        char* module_filename = NULL;
        char* replaced_filename = NULL;
        gpointer module_token = NULL;
        gboolean ownership_resolved = FALSE;

        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        while (dynamic_attach_ownership_thread_running &&
               (queued =
                    dlopen_interceptor_find_borrowed_request_unlocked()) ==
                   NULL) {
            pthread_cond_wait(&dynamic_attach_gate_cond,
                              &dynamic_attach_gate_mutex);
        }
        if (!dynamic_attach_ownership_thread_running) {
            pthread_mutex_unlock(&dynamic_attach_gate_mutex);
            break;
        }

#ifdef PEAK_ENABLE_TEST_HOOKS
        pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
        if (dynamic_attach_test_hold_ownership) {
            dynamic_attach_test_ownership_is_waiting = TRUE;
            pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
            pthread_mutex_unlock(&dynamic_attach_gate_mutex);
            while (dynamic_attach_test_hold_ownership) {
                pthread_cond_wait(&dynamic_attach_test_callback_cond,
                                  &dynamic_attach_test_callback_mutex);
            }
            dynamic_attach_test_ownership_is_waiting = FALSE;
            pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
            continue;
        }
        pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
#endif

        queued->state = PEAK_DLOPEN_REQUEST_PINNING;
        ownership_ticket = queued->ownership_ticket;
        application_handle = queued->handle;
        fallback_filename = queued->filename;
        binding_flags = queued->binding_flags;
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);

#ifdef PEAK_ENABLE_TEST_HOOKS
        pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
        while (dynamic_attach_test_hold_ownership_pin) {
            dynamic_attach_test_ownership_pin_is_waiting = TRUE;
            pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
            pthread_cond_wait(&dynamic_attach_test_callback_cond,
                              &dynamic_attach_test_callback_mutex);
        }
        dynamic_attach_test_ownership_pin_is_waiting = FALSE;
        pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
#endif

        /*
         * This thread normally duplicates the exact reference outside the
         * callback. An application dlclose racing this work may
         * transfer its existing reference instead; commit below detects that
         * state and releases the now-redundant duplicate.
         */
        retained_handle =
            dlopen_interceptor_pin_dynamic_handle_reference(
                application_handle,
                fallback_filename,
                binding_flags,
                &module_filename,
                &module_token);

        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        queued =
            dlopen_interceptor_find_ticket_unlocked(ownership_ticket);
        if (queued != NULL &&
            queued->state == PEAK_DLOPEN_REQUEST_PINNING &&
            queued->reference_transferred &&
            retained_handle != NULL) {
            /*
             * Keep this request PINNING and pending until every loader access
             * is complete. The transferred application reference prevents
             * unload while the redundant exact pin is closed outside locks.
             */
            pthread_mutex_unlock(&dynamic_attach_gate_mutex);
            dlopen_interceptor_close_ownership_reference(retained_handle);
            retained_handle = NULL;
            pthread_mutex_lock(&dynamic_attach_gate_mutex);
            queued =
                dlopen_interceptor_find_ticket_unlocked(ownership_ticket);
        }
        if (queued != NULL &&
            queued->state == PEAK_DLOPEN_REQUEST_PINNING) {
            dlopen_interceptor_resolve_pending_ownership_unlocked(queued);
            if (queued->reference_transferred) {
                if (retained_handle != NULL) {
                    replaced_filename = queued->filename;
                    queued->filename = module_filename;
                    queued->module_token = module_token;
                    module_filename = NULL;
                }
                queued->state = PEAK_DLOPEN_REQUEST_READY;
                queued->handle_owned = TRUE;
            } else if (retained_handle != NULL) {
                replaced_filename = queued->filename;
                queued->handle = retained_handle;
                queued->filename = module_filename;
                queued->module_token = module_token;
                queued->state = PEAK_DLOPEN_REQUEST_READY;
                queued->handle_owned = TRUE;
                retained_handle = NULL;
                module_filename = NULL;
            } else {
                queued->handle = NULL;
                queued->module_token = NULL;
                queued->state = PEAK_DLOPEN_REQUEST_PIN_FAILED;
                queued->handle_owned = FALSE;
                dynamic_attach_drop_noload_count++;
            }
            ownership_resolved = TRUE;
        }
        pthread_cond_broadcast(&dynamic_attach_gate_cond);
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);

        if (ownership_resolved) {
            peak_general_listener_controller_wake();
        }
        g_free(replaced_filename);
        g_free(module_filename);
        if (retained_handle != NULL) {
            dlopen_interceptor_close_ownership_reference(retained_handle);
        }
    }

    return NULL;
}

static gboolean
dlopen_interceptor_start_ownership_thread(void)
{
    gboolean started;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dynamic_attach_ownership_thread_started) {
        started = dynamic_attach_ownership_thread_running;
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        return started;
    }
    dynamic_attach_ownership_thread_running = TRUE;
    pthread_listener_mark_next_created_thread_helper();
    if (pthread_create(&dynamic_attach_ownership_thread,
                       NULL,
                       dlopen_interceptor_ownership_thread_main,
                       NULL) == 0) {
        dynamic_attach_ownership_thread_started = TRUE;
        while (!dynamic_attach_ownership_thread_ready) {
            pthread_cond_wait(&dynamic_attach_gate_cond,
                              &dynamic_attach_gate_mutex);
        }
        started = TRUE;
    } else {
        dynamic_attach_ownership_thread_running = FALSE;
        started = FALSE;
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return started;
}

static void
dlopen_interceptor_stop_ownership_thread(void)
{
    pthread_t thread;
    gboolean should_join;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    should_join = dynamic_attach_ownership_thread_started;
    thread = dynamic_attach_ownership_thread;
    dynamic_attach_ownership_thread_running = FALSE;
    pthread_cond_broadcast(&dynamic_attach_gate_cond);
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    if (should_join) {
        pthread_join(thread, NULL);
    }

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_ownership_thread_started = FALSE;
    dynamic_attach_ownership_thread_ready = FALSE;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

static void*
dlopen_interceptor_release_dynamic_attach_request_metadata(
    PeakDlopenDynamicAttachRequest* request)
{
    void* handle_to_close = NULL;

    if (request->handle != NULL &&
        request->handle_owned &&
        !request->handle_retained) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        if (request->handle != PEAK_DLOPEN_TEST_RETRY_HANDLE)
#endif
        {
            handle_to_close = request->handle;
        }
    }

    request->handle = NULL;
    g_free(request->filename);
    request->filename = NULL;
    request->binding_flags = 0;
    request->scope = PEAK_DLOPEN_ATTACH_ALL;
    request->module_token = NULL;
    request->source_handle_token = NULL;
    request->ownership_ticket = 0;
    request->discovery_cursor = 0;
    request->state = PEAK_DLOPEN_REQUEST_EMPTY;
    request->handle_owned = FALSE;
    request->reference_transferred = FALSE;
    request->handle_retained = FALSE;
    return handle_to_close;
}

static void
dlopen_interceptor_release_dynamic_attach_request(
    PeakDlopenDynamicAttachRequest* request)
{
    void* handle_to_close =
        dlopen_interceptor_release_dynamic_attach_request_metadata(request);

    if (handle_to_close != NULL) {
        (void)dlopen_interceptor_internal_dlclose(handle_to_close);
    }
}

static gboolean
dlopen_interceptor_flush_teardown(void)
{
    const unsigned int max_attempts = 100;

    if (dlopen_interceptor == NULL) {
        return TRUE;
    }

    for (unsigned int attempt = 0; attempt < max_attempts; attempt++) {
        if (gum_interceptor_flush(dlopen_interceptor)) {
            return TRUE;
        }
        usleep(1000);
    }

    return gum_interceptor_flush(dlopen_interceptor);
}

static gboolean
dlopen_interceptor_begin_dynamic_attach_drain(size_t* initial_queue_length)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    gboolean ready = dynamic_attach_queue_length != 0 &&
        (dynamic_attach_queue[dynamic_attach_queue_head].state ==
             PEAK_DLOPEN_REQUEST_READY ||
         dynamic_attach_queue[dynamic_attach_queue_head].state ==
             PEAK_DLOPEN_REQUEST_PIN_FAILED);
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
    ready = !startup_reconcile_collecting &&
        (ready || startup_reconcile_requests != NULL);
#endif
    if (dynamic_attach_state != PEAK_DLOPEN_CONTROLLER_OPEN ||
        dynamic_attach_drain_active ||
        active_dlopen_callback_count != 0 ||
        !ready) {
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        return FALSE;
    }

    if (initial_queue_length != NULL) {
        *initial_queue_length = dynamic_attach_queue_length;
    }
    dynamic_attach_drain_active = TRUE;
    active_dynamic_attach_count++;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return TRUE;
}

static void
dlopen_interceptor_end_dynamic_attach_drain(void)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_drain_active = FALSE;
    if (active_dynamic_attach_count > 0) {
        active_dynamic_attach_count--;
    }
    /*
     * Wake callbacks that arrived after the drain closed admission.  Shutdown
     * waiters use the same condition and safely recheck their own predicate.
     */
    pthread_cond_broadcast(&dynamic_attach_gate_cond);
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

static void dlopen_interceptor_drain_dynamic_attach_queue_with_budget(size_t max_requests);

static gboolean
dlopen_interceptor_pop_dynamic_attach_request(PeakDlopenDynamicAttachRequest* request)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dynamic_attach_queue_length == 0 ||
        (dynamic_attach_queue[dynamic_attach_queue_head].state !=
             PEAK_DLOPEN_REQUEST_READY &&
         dynamic_attach_queue[dynamic_attach_queue_head].state !=
             PEAK_DLOPEN_REQUEST_PIN_FAILED)) {
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        return FALSE;
    }

    *request = dynamic_attach_queue[dynamic_attach_queue_head];
    dynamic_attach_queue[dynamic_attach_queue_head] =
        (PeakDlopenDynamicAttachRequest){ 0 };
    dynamic_attach_queue_head =
        (dynamic_attach_queue_head + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
    dynamic_attach_queue_length--;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    return TRUE;
}

static gboolean
dlopen_interceptor_requeue_dynamic_attach_request(PeakDlopenDynamicAttachRequest* request)
{
    gboolean requeued = FALSE;

    if (request->handle == NULL || !request->handle_owned ||
        request->state != PEAK_DLOPEN_REQUEST_READY) {
        return FALSE;
    }

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dlopen_interceptor_queue_can_accept_unlocked()) {
        dynamic_attach_queue[dynamic_attach_queue_tail] = *request;
        dynamic_attach_queue_tail =
            (dynamic_attach_queue_tail + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
        dynamic_attach_queue_length++;
        dynamic_attach_requeue_count++;
        if (dynamic_attach_queue_length > dynamic_attach_queue_max_depth) {
            dynamic_attach_queue_max_depth = dynamic_attach_queue_length;
        }
        request->handle = NULL;
        request->filename = NULL;
        request->module_token = NULL;
        request->source_handle_token = NULL;
        request->ownership_ticket = 0;
        request->discovery_cursor = 0;
        request->state = PEAK_DLOPEN_REQUEST_EMPTY;
        request->handle_owned = FALSE;
        request->reference_transferred = FALSE;
        request->handle_retained = FALSE;
        requeued = TRUE;
    } else {
        dynamic_attach_drop_requeue_count++;
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    return requeued;
}

static void
dlopen_interceptor_discard_dynamic_attach_queue(void)
{
    PeakDlopenDynamicAttachRequest request = { 0 };

    while (dlopen_interceptor_pop_dynamic_attach_request(&request)) {
        dlopen_interceptor_release_dynamic_attach_request(&request);
    }
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    GArray* requests = startup_reconcile_requests;
    startup_reconcile_requests = NULL;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    if (requests != NULL) {
        for (guint i = 0; i < requests->len; i++) {
            dlopen_interceptor_release_dynamic_attach_request(
                &g_array_index(requests, PeakDlopenDynamicAttachRequest, i));
        }
        g_array_unref(requests);
    }
#endif
}

static uint64_t
dlopen_interceptor_enqueue_dynamic_attach_request(
    void* application_handle,
    const char* filename,
    int binding_flags,
    PeakDlopenAttachScope scope)
{
#ifdef RTLD_NOLOAD
    char* filename_copy;
    size_t filename_length;
    PeakDlopenDynamicAttachRequest* queued;
    uint64_t ownership_ticket = 0;

    if (application_handle == NULL || filename == NULL) {
        return 0;
    }
    filename_length = strlen(filename);
    if (filename_length == G_MAXSIZE) {
        return 0;
    }
    filename_copy = g_try_malloc(filename_length + 1);
    if (filename_copy == NULL) {
        return 0;
    }
    memcpy(filename_copy, filename, filename_length + 1);

    /*
     * The real application dlopen has returned, but its result has not yet
     * been handed back to the caller. Publish only the borrowed result and
     * copied argument here. The ownership thread will pin and validate this
     * exact link-map asynchronously; a racing application dlclose transfers
     * the just-acquired reference instead of waiting for that work.
     */
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dynamic_attach_state != PEAK_DLOPEN_CONTROLLER_OPEN) {
        dynamic_attach_drop_closed_count++;
    } else if (!dynamic_attach_ownership_thread_started ||
               !dynamic_attach_ownership_thread_running) {
        dynamic_attach_drop_closed_count++;
    } else if ((queued = dlopen_interceptor_find_queued_request_unlocked(
                    filename,
                    application_handle)) != NULL) {
        dlopen_interceptor_merge_queued_request_unlocked(queued,
                                                         binding_flags,
                                                         scope);
        ownership_ticket = queued->ownership_ticket;
    } else if (!dlopen_interceptor_queue_can_accept_unlocked()) {
        if (dynamic_attach_queue_length >=
            PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY) {
            dynamic_attach_drop_full_count++;
        } else {
            dynamic_attach_drop_closed_count++;
        }
    } else {
        dynamic_attach_queue[dynamic_attach_queue_tail].handle =
            application_handle;
        dynamic_attach_queue[dynamic_attach_queue_tail].filename =
            filename_copy;
        dynamic_attach_queue[dynamic_attach_queue_tail].binding_flags =
            binding_flags;
        dynamic_attach_queue[dynamic_attach_queue_tail].scope = scope;
        dynamic_attach_queue[dynamic_attach_queue_tail].module_token = NULL;
        dynamic_attach_queue[dynamic_attach_queue_tail].source_handle_token =
            application_handle;
        ownership_ticket =
            dlopen_interceptor_next_ownership_ticket_unlocked();
        dynamic_attach_queue[dynamic_attach_queue_tail].ownership_ticket =
            ownership_ticket;
        dynamic_attach_queue[dynamic_attach_queue_tail].state =
            PEAK_DLOPEN_REQUEST_BORROWED;
        dynamic_attach_queue[dynamic_attach_queue_tail].handle_owned = FALSE;
        dynamic_attach_queue[dynamic_attach_queue_tail].handle_retained =
            FALSE;
        dynamic_attach_queue_tail =
            (dynamic_attach_queue_tail + 1) %
            PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
        dynamic_attach_queue_length++;
        dynamic_attach_enqueue_count++;
        atomic_fetch_add_explicit(&dynamic_attach_pending_ownership_count,
                                  1,
                                  memory_order_release);
        if (dynamic_attach_queue_length > dynamic_attach_queue_max_depth) {
            dynamic_attach_queue_max_depth = dynamic_attach_queue_length;
        }
        filename_copy = NULL;
        pthread_cond_broadcast(&dynamic_attach_gate_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    g_free(filename_copy);
    return ownership_ticket;
#else
    (void)application_handle;
    (void)filename;
    (void)binding_flags;
    (void)scope;
    return 0;
#endif
}

#ifdef PEAK_ENABLE_TEST_HOOKS
void
dlopen_interceptor_test_reset_selector_diagnostics(void)
{
    atomic_store_explicit(&dynamic_attach_test_deferred_module_sync_drains, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&dynamic_attach_test_selector_resolver_batches, 0,
                          memory_order_relaxed);
}

void
dlopen_interceptor_test_get_selector_diagnostics(
    PeakDlopenSelectorDiagnostics* diagnostics)
{
    if (diagnostics == NULL) {
        return;
    }
    diagnostics->deferred_module_sync_drains = atomic_load_explicit(
        &dynamic_attach_test_deferred_module_sync_drains, memory_order_relaxed);
    diagnostics->selector_resolver_batches = atomic_load_explicit(
        &dynamic_attach_test_selector_resolver_batches, memory_order_relaxed);
}

void
dlopen_interceptor_test_reset_dynamic_attach(gboolean open)
{
    GPtrArray* retained_handles;
    GHashTable* completed_fftw_modules;

    dlopen_interceptor_discard_dynamic_attach_queue();

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_state =
        open ? PEAK_DLOPEN_CONTROLLER_OPEN : PEAK_DLOPEN_CONTROLLER_CLOSED;
    active_dynamic_attach_count = 0;
    active_dlopen_callback_count = 0;
    dynamic_attach_drain_active = FALSE;
    dynamic_attach_queue_head = 0;
    dynamic_attach_queue_tail = 0;
    dynamic_attach_queue_length = 0;
    memset(dynamic_attach_queue, 0, sizeof(dynamic_attach_queue));
    dynamic_attach_test_callback_waiting_for_drain = FALSE;
    dynamic_attach_enqueue_count = 0;
    dynamic_attach_drain_count = 0;
    dynamic_attach_requeue_count = 0;
    dynamic_attach_drop_full_count = 0;
    dynamic_attach_drop_closed_count = 0;
    dynamic_attach_drop_noload_count = 0;
    dynamic_attach_drop_requeue_count = 0;
    dynamic_attach_partial_success_count = 0;
    dynamic_attach_retained_handle_count = 0;
    dynamic_attach_next_ownership_ticket = 1;
    atomic_store_explicit(&dynamic_attach_pending_ownership_count,
                          0,
                          memory_order_release);
    dynamic_attach_queue_max_depth = 0;
    atomic_store_explicit(&dlopen_listener_owner_pid,
                          open ? getpid() : 0,
                          memory_order_release);
    atomic_store_explicit(&dlclose_guard_owner_pid,
                          open ? getpid() : 0,
                          memory_order_release);
    retained_handles = dynamic_attach_retained_handles;
    dynamic_attach_retained_handles = NULL;
    completed_fftw_modules = dlopen_completed_fftw_modules;
    dlopen_completed_fftw_modules = NULL;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    if (completed_fftw_modules != NULL) {
        g_hash_table_unref(completed_fftw_modules);
    }
    if (retained_handles != NULL) {
        g_ptr_array_free(retained_handles, TRUE);
    }
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    dynamic_attach_test_hold_callback = FALSE;
    dynamic_attach_test_callback_is_waiting = FALSE;
    dynamic_attach_test_hold_drain = FALSE;
    dynamic_attach_test_drain_is_waiting = FALSE;
    dynamic_attach_test_hold_ownership = FALSE;
    dynamic_attach_test_ownership_is_waiting = FALSE;
    dynamic_attach_test_hold_ownership_pin = FALSE;
    dynamic_attach_test_ownership_pin_is_waiting = FALSE;
    dynamic_attach_test_hold_dlclose_guard = FALSE;
    dynamic_attach_test_dlclose_guard_is_waiting = FALSE;
    pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

void
dlopen_interceptor_test_set_manual_drain(gboolean enabled)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_test_manual_drain = enabled;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

static gboolean
dlopen_interceptor_test_enqueue_dynamic_attach(
    const char* filename,
    void* handle)
{
    char* filename_copy = g_strdup(filename != NULL ? filename : "<test>");
    gboolean accepted = FALSE;
    PeakDlopenDynamicAttachRequest* queued;

    if (filename_copy == NULL) {
        return FALSE;
    }
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    queued = dlopen_interceptor_find_queued_request_unlocked(filename_copy,
                                                             NULL);
    if (dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN &&
        queued != NULL) {
        dlopen_interceptor_merge_queued_request_unlocked(
            queued,
            RTLD_LAZY,
            PEAK_DLOPEN_ATTACH_ALL);
        accepted = TRUE;
    } else if (dlopen_interceptor_queue_can_accept_unlocked()) {
        dynamic_attach_queue[dynamic_attach_queue_tail].handle = handle;
        dynamic_attach_queue[dynamic_attach_queue_tail].filename = filename_copy;
        dynamic_attach_queue[dynamic_attach_queue_tail].binding_flags =
            RTLD_LAZY;
        dynamic_attach_queue[dynamic_attach_queue_tail].scope =
            PEAK_DLOPEN_ATTACH_ALL;
        dynamic_attach_queue[dynamic_attach_queue_tail].module_token = NULL;
        dynamic_attach_queue[dynamic_attach_queue_tail].source_handle_token =
            NULL;
        dynamic_attach_queue[dynamic_attach_queue_tail].ownership_ticket =
            dlopen_interceptor_next_ownership_ticket_unlocked();
        dynamic_attach_queue[dynamic_attach_queue_tail].state =
            PEAK_DLOPEN_REQUEST_READY;
        dynamic_attach_queue[dynamic_attach_queue_tail].handle_owned =
            handle != NULL;
        dynamic_attach_queue[dynamic_attach_queue_tail].handle_retained =
            FALSE;
        filename_copy = NULL;
        dynamic_attach_queue_tail =
            (dynamic_attach_queue_tail + 1) %
            PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
        dynamic_attach_queue_length++;
        dynamic_attach_enqueue_count++;
        if (dynamic_attach_queue_length > dynamic_attach_queue_max_depth) {
            dynamic_attach_queue_max_depth = dynamic_attach_queue_length;
        }
        accepted = TRUE;
    } else if (dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN &&
               dynamic_attach_queue_length >=
                   PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY) {
        dynamic_attach_drop_full_count++;
    } else {
        dynamic_attach_drop_closed_count++;
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    g_free(filename_copy);
    return accepted;
}

gboolean
dlopen_interceptor_test_enqueue_dummy_dynamic_attach(const char* filename)
{
    return dlopen_interceptor_test_enqueue_dynamic_attach(filename, NULL);
}

gboolean
dlopen_interceptor_test_enqueue_retry_dynamic_attach(const char* filename)
{
    return dlopen_interceptor_test_enqueue_dynamic_attach(
        filename,
        PEAK_DLOPEN_TEST_RETRY_HANDLE);
}

gboolean
dlopen_interceptor_test_enqueue_loaded_dynamic_attach(
    const char* filename,
    void* application_handle)
{
    uint64_t ownership_ticket =
        dlopen_interceptor_enqueue_dynamic_attach_request(
            application_handle,
            filename,
            RTLD_LAZY,
            PEAK_DLOPEN_ATTACH_ALL);

    return ownership_ticket != 0 &&
        dlopen_interceptor_wait_for_owned_request(ownership_ticket);
}

void
dlopen_interceptor_test_drain_dynamic_attach_queue(void)
{
    dynamic_attach_test_explicit_drain = TRUE;
    dlopen_interceptor_drain_dynamic_attach_queue();
    dynamic_attach_test_explicit_drain = FALSE;
}

void
dlopen_interceptor_test_normal_drain_dynamic_attach_queue(void)
{
    dlopen_interceptor_drain_dynamic_attach_queue();
}

void
dlopen_interceptor_test_hold_dynamic_attach_drain(gboolean hold)
{
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    dynamic_attach_test_hold_drain = hold;
    if (!hold) {
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

void
dlopen_interceptor_test_hold_ownership_broker(gboolean hold)
{
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    dynamic_attach_test_hold_ownership = hold;
    if (!hold) {
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

gboolean
dlopen_interceptor_test_ownership_broker_waiting(void)
{
    gboolean waiting;

    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    waiting = dynamic_attach_test_ownership_is_waiting;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
    return waiting;
}

void
dlopen_interceptor_test_hold_ownership_pin(gboolean hold)
{
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    dynamic_attach_test_hold_ownership_pin = hold;
    if (!hold) {
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

gboolean
dlopen_interceptor_test_ownership_pin_waiting(void)
{
    gboolean waiting;

    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    waiting = dynamic_attach_test_ownership_pin_is_waiting;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
    return waiting;
}

void
dlopen_interceptor_test_hold_dlclose_guard(gboolean hold)
{
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    dynamic_attach_test_hold_dlclose_guard = hold;
    if (!hold) {
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

gboolean
dlopen_interceptor_test_dlclose_guard_waiting(void)
{
    gboolean waiting;

    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    waiting = dynamic_attach_test_dlclose_guard_is_waiting;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
    return waiting;
}

gboolean
dlopen_interceptor_test_dlclose_guard_reverting(void)
{
    return atomic_load_explicit(&dlclose_guard_route_state,
                                memory_order_seq_cst) ==
        PEAK_DLCLOSE_GUARD_REVERTING;
}

size_t
dlopen_interceptor_test_pending_ownership_count(void)
{
    return atomic_load_explicit(&dynamic_attach_pending_ownership_count,
                                memory_order_acquire);
}

gboolean
dlopen_interceptor_test_dynamic_attach_drain_waiting(void)
{
    gboolean waiting;

    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    waiting = dynamic_attach_test_drain_is_waiting;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
    return waiting;
}

gboolean
dlopen_interceptor_test_callback_waiting_for_drain(void)
{
    gboolean waiting;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    waiting = dynamic_attach_test_callback_waiting_for_drain;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return waiting;
}

gboolean
dlopen_interceptor_test_begin_callback(void)
{
    return dlopen_interceptor_begin_callback();
}

void
dlopen_interceptor_test_end_callback(void)
{
    (void)dlopen_interceptor_end_callback();
}

void
dlopen_interceptor_test_hold_callback(gboolean hold)
{
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    dynamic_attach_test_hold_callback = hold;
    if (!hold) {
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
    }
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

gboolean
dlopen_interceptor_test_callback_waiting(void)
{
    gboolean waiting;

    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    waiting = dynamic_attach_test_callback_is_waiting;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
    return waiting;
}

static void
dlopen_interceptor_test_wait_at_callback_barrier(void)
{
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    while (dynamic_attach_test_hold_callback) {
        dynamic_attach_test_callback_is_waiting = TRUE;
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
        pthread_cond_wait(&dynamic_attach_test_callback_cond,
                          &dynamic_attach_test_callback_mutex);
    }
    dynamic_attach_test_callback_is_waiting = FALSE;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
}

void
dlopen_interceptor_test_record_noload_drop(void)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_drop_noload_count++;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

void
dlopen_interceptor_test_record_requeue_drop(void)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_drop_requeue_count++;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
}

void
dlopen_interceptor_test_record_partial_success_with_retained_handle(void)
{
    PeakDlopenDynamicAttachRequest request = {
        .handle = PEAK_DLOPEN_TEST_RETAINED_HANDLE,
        .state = PEAK_DLOPEN_REQUEST_READY,
        .handle_owned = TRUE
    };

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_partial_success_count++;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    dlopen_interceptor_retain_dynamic_handle(&request, FALSE);
}

void
dlopen_interceptor_test_release_retained_dynamic_handles(void)
{
    dlopen_interceptor_release_retained_dynamic_handles();
}

size_t
dlopen_interceptor_test_retained_handle_slots(void)
{
    size_t slots = 0;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dynamic_attach_retained_handles != NULL) {
        slots = dynamic_attach_retained_handles->len;
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    return slots;
}

gboolean
dlopen_interceptor_test_retryable_prepare_status(int status)
{
    return dlopen_interceptor_dynamic_attach_prepare_is_retryable(
        (PeakDetachStatus)status);
}

void
dlopen_interceptor_test_trace_counters(const char* event)
{
    dlopen_interceptor_init_runtime_config();
    dlopen_interceptor_trace_counters(event);
}

#endif

static void
dlopen_interceptor_release_attach_candidate(
    PeakDlopenAttachCandidate* candidate)
{
    if (candidate->listener != NULL) {
        peak_general_listener_free(PEAKGENERAL_LISTENER(candidate->listener));
        g_object_unref(candidate->listener);
        candidate->listener = NULL;
    }
    g_free(candidate->demangled_name);
    candidate->demangled_name = NULL;
}

static void
dlopen_interceptor_release_resolved_targets(PeakDlopenResolvedTarget* targets,
                                            size_t target_count)
{
    if (targets == NULL) {
        return;
    }
    for (size_t i = 0; i < target_count; i++) {
        g_free(targets[i].demangled);
    }
    g_free(targets);
}

static gboolean
dlopen_interceptor_target_uses_selector_resolution(const char* target)
{
    return target != NULL &&
           (g_str_has_prefix(target, "_Z") || strstr(target, "::") != NULL ||
            strchr(target, '(') != NULL || strchr(target, '<') != NULL ||
            strchr(target, '!') != NULL ||
            strstr(target, "operator") != NULL ||
            (strchr(target, '+') != NULL &&
             peak_target_selector_has_top_level_offset(target)));
}

static gboolean
dlopen_interceptor_symbol_matches_candidate_module(
    gpointer symbol,
    const PeakTargetSymbolCandidate* candidate,
    const PeakDlopenDynamicAttachRequest* request)
{
    Dl_info details = {0};

    if (symbol == NULL || candidate == NULL || request == NULL ||
        dladdr(symbol, &details) == 0 || details.dli_fname == NULL) {
        return FALSE;
    }
#if defined(__linux__)
    if (request->module_token != NULL) {
        struct link_map* module_map = NULL;

        return dladdr1(symbol, &details, (void**)&module_map,
                       RTLD_DL_LINKMAP) != 0 &&
               module_map == (struct link_map*)request->module_token;
    }
#endif
    return peak_target_resolver_module_matches(candidate->module,
                                               details.dli_fname);
}

static gboolean
dlopen_interceptor_initialize_attach_candidate(
    size_t hook_id,
    gpointer dynamic_hook_address,
    const char* demangled_name,
    GumInterceptor* target_interceptor,
    PeakDlopenAttachCandidate* candidate,
    PeakDetachRequest* mutation_request)
{
    memset(candidate, 0, sizeof(*candidate));
    memset(mutation_request, 0, sizeof(*mutation_request));
    if (!peak_general_listener_attach_target_is_supported(
            peak_hook_strings[hook_id],
            dynamic_hook_address)) {
        g_printerr("[peak] skipping dynamic Gum attach for hook %lu (%s): unsafe Gum prologue\n",
                   (unsigned long)hook_id,
                   peak_hook_strings[hook_id] != NULL
                       ? peak_hook_strings[hook_id]
                       : "<unknown>");
        return FALSE;
    }

    candidate->demangled_name =
        g_strdup(demangled_name != NULL ? demangled_name : peak_hook_strings[hook_id]);
    candidate->listener =
        g_object_new(PEAKGENERAL_TYPE_LISTENER, NULL);
    PEAKGENERAL_LISTENER(candidate->listener)->hook_id = hook_id;
    if (!peak_general_listener_is_ready(
            PEAKGENERAL_LISTENER(candidate->listener))) {
        g_printerr("[peak] skipping dynamic Gum attach for hook %lu (%s): unable to allocate listener statistics: %s\n",
                   (unsigned long)hook_id,
                   peak_hook_strings[hook_id] != NULL
                       ? peak_hook_strings[hook_id]
                       : "<unknown>",
                   g_strerror(PEAKGENERAL_LISTENER(candidate->listener)
                                  ->fast_stats_errno));
        peak_general_listener_free(
            PEAKGENERAL_LISTENER(candidate->listener));
        g_object_unref(candidate->listener);
        candidate->listener = NULL;
        g_free(candidate->demangled_name);
        candidate->demangled_name = NULL;
        return FALSE;
    }
    peak_gum_target_attach_plan(dynamic_hook_address,
                                &candidate->attach_plan);

    *mutation_request = (PeakDetachRequest){
        .hook_id = hook_id,
        .symbol_name = peak_hook_strings[hook_id],
        .function_address = dynamic_hook_address,
        .interceptor = target_interceptor,
        .listener = candidate->listener,
        .operation = PEAK_DETACH_OPERATION_ATTACH,
        .attach_options = &candidate->attach_plan.options,
        .blocked_pc_start = candidate->attach_plan.mutation_guard_size > 0
            ? candidate->attach_plan.mutation_address
            : NULL,
        .blocked_pc_size = candidate->attach_plan.mutation_guard_size
    };
    return TRUE;
}

static void
dlopen_interceptor_publish_attach_candidate(
    PeakDlopenAttachCandidate* candidate,
    const PeakDetachRequest* mutation_request,
    gboolean* retained_handle_for_hooks)
{
    size_t hook_id = mutation_request->hook_id;

    hook_address[hook_id] = mutation_request->function_address;
    peak_demangled_strings[hook_id] = candidate->demangled_name;
    array_listener[hook_id] = candidate->listener;
    dlopen_interceptor_mark_target_resolved_unlocked(hook_id);
    peak_general_listener_controller_mark_attached_unlocked(hook_id);
    candidate->demangled_name = NULL;
    candidate->listener = NULL;
    *retained_handle_for_hooks = TRUE;
}

static void
dlopen_interceptor_log_attach_prepare_result(
    const PeakDetachRequest* mutation_request,
    PeakDetachStatus status,
    gboolean retryable)
{
    peak_log_debug("[peak] %s dynamic Gum attach for hook %lu (%s): %s\n",
                   retryable ? "retrying" : "skipping",
                   (unsigned long)mutation_request->hook_id,
                   mutation_request->symbol_name != NULL
                       ? mutation_request->symbol_name
                       : "<unknown>",
                   peak_detach_controller_status_string(status));
}

static void
dlopen_interceptor_log_gum_attach_failure(
    const PeakDetachRequest* mutation_request,
    GumAttachReturn status)
{
    g_printerr("[peak] dynamic Gum attach failed for hook %lu (%s), status=%d\n",
               (unsigned long)mutation_request->hook_id,
               mutation_request->symbol_name != NULL
                   ? mutation_request->symbol_name
                   : "<unknown>",
               status);
}

static void
dlopen_interceptor_attach_candidate_scalar(
    PeakDlopenAttachCandidate* candidate,
    PeakDetachRequest* mutation_request,
    gboolean* retained_handle_for_hooks,
    gboolean* retry_later)
{
    PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;

    if (!peak_detach_controller_prepare_hook_mutation(mutation_request,
                                                      &detach_status)) {
        gboolean retryable =
            dlopen_interceptor_dynamic_attach_prepare_is_retryable(
                detach_status);
        if (retryable) {
            *retry_later = TRUE;
        }
        dlopen_interceptor_log_attach_prepare_result(mutation_request,
                                                     detach_status,
                                                     retryable);
        dlopen_interceptor_release_attach_candidate(candidate);
        return;
    }

    gboolean staged = peak_detach_controller_current_mutation_uses_physical_patch();
    if (!staged) gum_interceptor_begin_transaction(mutation_request->interceptor);
    GumAttachReturn attach_status =
        peak_general_listener_gum_attach_target(
            mutation_request->interceptor,
            mutation_request->function_address,
            candidate->listener,
            &candidate->attach_plan);
    if (!staged) gum_interceptor_end_transaction(mutation_request->interceptor);
    if (!peak_detach_controller_finish_hook_mutation(mutation_request,
                                                     &detach_status)) {
        peak_detach_controller_abort_after_failed_finish(
            "dynamic attach finish",
            detach_status);
    }
    if (attach_status == GUM_ATTACH_OK) {
        dlopen_interceptor_publish_attach_candidate(candidate,
                                                    mutation_request,
                                                    retained_handle_for_hooks);
    } else {
        dlopen_interceptor_log_gum_attach_failure(mutation_request,
                                                  attach_status);
        dlopen_interceptor_release_attach_candidate(candidate);
    }
}

static void
dlopen_interceptor_attach_candidate_batch(
    PeakDlopenAttachCandidate* candidates,
    PeakDetachRequest* mutation_requests,
    PeakDetachBatchResult* batch_results,
    GumAttachReturn* attach_statuses,
    size_t candidate_count,
    gboolean* retained_handle_for_hooks,
    gboolean* retry_later)
{
    PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;
    size_t prepared_count = 0;

    for (size_t i = 0; i < candidate_count; i++) {
        attach_statuses[i] = GUM_ATTACH_WRONG_SIGNATURE;
    }
    (void)peak_detach_controller_prepare_hook_mutation_batch(
        mutation_requests,
        candidate_count,
        batch_results,
        &prepared_count,
        &detach_status);

    if (prepared_count > 0) {
        gboolean staged = peak_detach_controller_current_mutation_uses_physical_patch();
        if (!staged) gum_interceptor_begin_transaction(mutation_requests[0].interceptor);
        for (size_t i = 0; i < candidate_count; i++) {
            if (!batch_results[i].prepared) {
                continue;
            }
            attach_statuses[i] =
                peak_general_listener_gum_attach_target(
                    mutation_requests[i].interceptor,
                    mutation_requests[i].function_address,
                    candidates[i].listener,
                    &candidates[i].attach_plan);
        }
        if (!staged) gum_interceptor_end_transaction(mutation_requests[0].interceptor);
        if (!peak_detach_controller_finish_hook_mutation_batch(
                &detach_status)) {
            peak_detach_controller_abort_after_failed_finish(
                "dynamic attach batch finish",
                detach_status);
        }
    }

    for (size_t i = 0; i < candidate_count; i++) {
        if (batch_results[i].prepared) {
            if (attach_statuses[i] == GUM_ATTACH_OK) {
                dlopen_interceptor_publish_attach_candidate(
                    &candidates[i],
                    &mutation_requests[i],
                    retained_handle_for_hooks);
            } else {
                dlopen_interceptor_log_gum_attach_failure(
                    &mutation_requests[i],
                    attach_statuses[i]);
                dlopen_interceptor_release_attach_candidate(&candidates[i]);
            }
            continue;
        }

        gboolean retryable =
            dlopen_interceptor_dynamic_attach_prepare_is_retryable(
                batch_results[i].status);
        if (retryable) {
            *retry_later = TRUE;
        }
        dlopen_interceptor_log_attach_prepare_result(
            &mutation_requests[i],
            batch_results[i].status,
            retryable);
        dlopen_interceptor_release_attach_candidate(&candidates[i]);
    }
}

static void
dlopen_interceptor_attach_candidates(
    PeakDlopenAttachCandidate* candidates,
    PeakDetachRequest* mutation_requests,
    PeakDetachBatchResult* batch_results,
    GumAttachReturn* attach_statuses,
    size_t candidate_count,
    gboolean use_batch,
    gboolean force_prepare_timeout,
    gboolean* retained_handle_for_hooks,
    gboolean* retry_later)
{
    if (force_prepare_timeout) {
        for (size_t i = 0; i < candidate_count; i++) {
            dlopen_interceptor_log_attach_prepare_result(
                &mutation_requests[i],
                PEAK_DETACH_STATUS_TIMEOUT,
                TRUE);
            dlopen_interceptor_release_attach_candidate(&candidates[i]);
        }
        *retry_later = TRUE;
        return;
    }
#ifndef PEAK_HAVE_FORK_PROFILE
    peak_gum_module_mutation_begin();
#endif
    if (use_batch) {
        dlopen_interceptor_attach_candidate_batch(candidates,
                                                  mutation_requests,
                                                  batch_results,
                                                  attach_statuses,
                                                  candidate_count,
                                                  retained_handle_for_hooks,
                                                  retry_later);
    } else {
        dlopen_interceptor_attach_candidate_scalar(&candidates[0],
                                                   &mutation_requests[0],
                                                   retained_handle_for_hooks,
                                                   retry_later);
    }
#ifndef PEAK_HAVE_FORK_PROFILE
    peak_gum_module_mutation_end();
#endif
}

static gboolean
dlopen_interceptor_path_equal(gconstpointer a, gconstpointer b)
{
    return strcmp(a, b) == 0;
}

/* Reconcile selected libraries that were loaded transitively: only the root
 * receives a dlopen callback. Each discovered module gets its own ordinary
 * owned request, so resolution, hook lifetime, and teardown use the same path.
 * Derived requests have no borrowed source handle and never rediscover modules. */
static gboolean
dlopen_interceptor_enqueue_selected_modules(
    PeakDlopenDynamicAttachRequest* source,
    const PeakDlopenResolvedTarget* targets,
    size_t count,
    GPtrArray* handles_to_close)
{
#if defined(__linux__) && defined(RTLD_NOLOAD)
    Lmid_t namespace_id;
    if (source->source_handle_token == NULL ||
        dlinfo(source->handle, RTLD_DI_LMID, &namespace_id) != 0 ||
        namespace_id != LM_ID_BASE) {
        return FALSE;
    }

    gboolean retry = FALSE;
    GHashTable* paths = g_hash_table_new_full(
        g_str_hash, dlopen_interceptor_path_equal, g_free, NULL);
    /* Target indices remain stable across retries. Resume where capacity ran
     * out, including when earlier modules still have unsupported symbols;
     * restarting those modules would starve the remaining selected modules. */
    for (size_t i = source->discovery_cursor; i < count; i++) {
        gchar* path = NULL;
        source->discovery_cursor = i + 1;
        if (targets[i].name == NULL ||
            !peak_target_resolver_dup_selector_module(targets[i].name, &path) ||
            path == NULL || strchr(path, G_DIR_SEPARATOR) == NULL ||
            peak_target_resolver_module_matches(path, source->filename) ||
            g_hash_table_contains(paths, path)) {
            g_free(path);
            continue;
        }
        g_hash_table_add(paths, path);
        gboolean queued = FALSE;
        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        size_t index = dynamic_attach_queue_head;
        for (size_t n = 0; n < dynamic_attach_queue_length; n++) {
            const PeakDlopenDynamicAttachRequest* pending =
                &dynamic_attach_queue[index];
            if (g_strcmp0(pending->filename, path) == 0 &&
                pending->state != PEAK_DLOPEN_REQUEST_PIN_FAILED) {
                queued = TRUE;
                break;
            }
            index = (index + 1) % PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
        }
        gboolean controller_open =
            dynamic_attach_state == PEAK_DLOPEN_CONTROLLER_OPEN;
        /* Reserve the last slot for the original request to resume discovery
         * after this bounded queue's derived requests have been drained. */
        gboolean can_accept = controller_open &&
            dynamic_attach_queue_length + 1 <
                PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        if (queued) continue;
        if (!can_accept) {
            retry = controller_open;
            if (retry) source->discovery_cursor = i;
            break;
        }

        PeakDlopenDynamicAttachRequest discovered = {0};
        discovered.handle = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
        if (discovered.handle == NULL) continue;
        long loaded_namespace;
        if (!dlopen_interceptor_loaded_module_identity(
                discovered.handle, path, &discovered.filename,
                &discovered.module_token, &loaded_namespace) ||
            loaded_namespace != LM_ID_BASE ||
            !peak_target_resolver_module_matches(path, discovered.filename)) {
            g_ptr_array_add(handles_to_close, discovered.handle);
            g_free(discovered.filename);
            continue;
        }
        discovered.binding_flags = RTLD_LAZY;
        discovered.scope = PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY;
        discovered.state = PEAK_DLOPEN_REQUEST_READY;
        discovered.handle_owned = TRUE;
        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        queued = dlopen_interceptor_find_queued_request_unlocked(
            discovered.filename, discovered.module_token) != NULL;
        if (!queued && dlopen_interceptor_queue_can_accept_unlocked()) {
            discovered.ownership_ticket =
                dlopen_interceptor_next_ownership_ticket_unlocked();
            dynamic_attach_queue[dynamic_attach_queue_tail] = discovered;
            dynamic_attach_queue_tail = (dynamic_attach_queue_tail + 1) %
                PEAK_DLOPEN_DYNAMIC_ATTACH_QUEUE_CAPACITY;
            dynamic_attach_queue_length++;
            dynamic_attach_enqueue_count++;
            if (dynamic_attach_queue_length > dynamic_attach_queue_max_depth)
                dynamic_attach_queue_max_depth = dynamic_attach_queue_length;
            discovered.handle = NULL;
            discovered.filename = NULL;
        }
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        if (discovered.handle != NULL)
            g_ptr_array_add(handles_to_close, discovered.handle);
        g_free(discovered.filename);
    }
    g_hash_table_unref(paths);
    return retry;
#else
    (void)source;
    (void)targets;
    (void)count;
    (void)handles_to_close;
    return FALSE;
#endif
}

static PeakDlopenAttachResult
dlopen_interceptor_attach_from_request(PeakDlopenDynamicAttachRequest* request,
                                       GPtrArray* handles_to_close)
{
    gboolean retained_handle_for_hooks = FALSE;
    gboolean retry_later = FALSE;
    gboolean completed_fftw_scan = FALSE;
    gboolean resolved_fftw_from_handle = FALSE;
    gboolean needs_resolution = FALSE;
    gboolean needs_selector_resolution = FALSE;
    gboolean needs_explicit_selector_resolution = FALSE;
    gboolean use_batch = FALSE;
    GumInterceptor* target_interceptor;
    PeakDlopenResolvedTarget* resolved_targets;
    PeakTargetResolveRequest* selector_resolutions = NULL;
    PeakDlopenAttachCandidate* attach_candidates = NULL;
    PeakDetachRequest* mutation_requests = NULL;
    PeakDetachBatchResult* batch_results = NULL;
    GumAttachReturn* attach_statuses = NULL;
    size_t target_count;
    size_t batch_capacity = 0;
    size_t candidate_count = 0;
    size_t resolved_count = 0;
    gboolean unresolved_non_fftw = FALSE;

#ifdef PEAK_ENABLE_TEST_HOOKS
    if (request->handle == PEAK_DLOPEN_TEST_RETRY_HANDLE) {
        return PEAK_DLOPEN_ATTACH_RETRY;
    }
#endif

    if (request->handle == NULL) {
        return PEAK_DLOPEN_ATTACH_DONE;
    }
    if ((request->scope == PEAK_DLOPEN_ATTACH_FFTW_ONLY ||
         request->scope == PEAK_DLOPEN_ATTACH_ALL) &&
        dlopen_interceptor_fftw_module_scan_completed(
            request->module_token)) {
        if (request->scope == PEAK_DLOPEN_ATTACH_FFTW_ONLY) {
            return PEAK_DLOPEN_ATTACH_DONE;
        }
        request->scope = PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY;
    }

    peak_general_listener_controller_lock();
    if (interceptor == NULL ||
        hook_address == NULL ||
        array_listener == NULL ||
        peak_hook_strings == NULL ||
        peak_demangled_strings == NULL) {
        peak_general_listener_controller_unlock();
        return PEAK_DLOPEN_ATTACH_DONE;
    }

    target_interceptor = interceptor;
    target_count = peak_hook_address_count;
    resolved_targets = g_try_new0(PeakDlopenResolvedTarget, target_count);
    if (resolved_targets == NULL) {
        peak_general_listener_controller_unlock();
        return PEAK_DLOPEN_ATTACH_DONE;
    }
    for (size_t i = 0; i < target_count; i++) {
        if (!dlopen_interceptor_target_is_unresolved_unlocked(i)) {
            continue;
        }
        if (dlopen_interceptor_target_matches_scope_unlocked(
                i,
                PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY)) {
            unresolved_non_fftw = TRUE;
        }
        if (dlopen_interceptor_target_matches_scope_unlocked(
                i,
                request->scope)) {
            resolved_targets[i].name = peak_hook_strings[i];
            needs_resolution = TRUE;
        }
    }
    atomic_store_explicit(&dlopen_may_have_unresolved_non_fftw,
                          unresolved_non_fftw,
                          memory_order_relaxed);
    peak_general_listener_controller_unlock();

    if (!needs_resolution) {
        dlopen_interceptor_release_resolved_targets(resolved_targets,
                                                    target_count);
        return PEAK_DLOPEN_ATTACH_DONE;
    }

    /*
     * Never hold the general-listener lock while entering the dynamic loader.
     * A dlopen on-leave callback still owns the loader lock on some platforms;
     * the controller taking these locks in the opposite order would deadlock.
     */
#if defined(GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION) && \
    GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION >= 2
    peak_general_listener_fast_ignore_current_thread();
    gum_interceptor_ignore_current_thread(target_interceptor);
#else
    peak_general_listener_fast_ignore_current_thread();
    gum_interceptor_ignore_current_thread(target_interceptor);
#endif
    retry_later = dlopen_interceptor_enqueue_selected_modules(
        request, resolved_targets, target_count, handles_to_close);
    for (size_t i = 0; i < target_count; i++) {
        if (resolved_targets[i].name != NULL) {
            gboolean explicit_selector =
                dlopen_interceptor_target_uses_selector_resolution(
                    resolved_targets[i].name);

            if (!explicit_selector) {
                resolved_targets[i].address = dlsym(request->handle,
                                                    resolved_targets[i].name);
                if (resolved_targets[i].address == NULL) {
#if defined(__linux__)
                    Lmid_t namespace_id;

                    /* Gum's Linux registry enumerates the base namespace.
                     * An isolated dlmopen owner can never appear there, so
                     * requeueing its ordinary miss would retain it forever.
                     * Keep handle-scoped dynamic hits above unchanged, and
                     * leave this target unresolved for another provider. */
                    if (dlinfo(request->handle, RTLD_DI_LMID,
                               &namespace_id) != 0 ||
                        namespace_id != LM_ID_BASE) {
                        continue;
                    }
#endif
                    resolved_targets[i].ordinary_symbol_fallback = TRUE;
                    resolved_targets[i].selector_applicable = TRUE;
                    needs_selector_resolution = TRUE;
                }
                continue;
            }

            gchar* selector_module = NULL;

            if (!peak_target_resolver_dup_selector_module(
                    resolved_targets[i].name, &selector_module)) {
                resolved_targets[i].terminal = TRUE;
                g_printerr("[peak] invalid dynamic target selector; refusing to attach: %s\n",
                           resolved_targets[i].name);
                continue;
            }
            if (request->filename == NULL ||
                !peak_target_resolver_module_matches(selector_module,
                                                      request->filename)) {
                g_free(selector_module);
                continue;
            }
            const gboolean path_qualified = selector_module != NULL &&
                strchr(selector_module, G_DIR_SEPARATOR) != NULL;
            g_free(selector_module);
            if (path_qualified) {
                needs_explicit_selector_resolution = TRUE;
            } else {
                /* Keep the symbol scan in the exact retained DSO. Gum's
                 * Linux registry cannot enumerate isolated namespaces. */
#if defined(__linux__) && defined(GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION) && \
    GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION >= 5
                Lmid_t namespace_id;

                if (dlinfo(request->handle, RTLD_DI_LMID, &namespace_id) != 0 ||
                    namespace_id != LM_ID_BASE) {
                    continue;
                }
                if (request->module_token != NULL &&
                    gum_interceptor_peak_deferred_module_sync_available()) {
                    resolved_targets[i].owned_selector = TRUE;
                }
#endif
                if (!resolved_targets[i].owned_selector) {
                    peak_log_warn("[peak] cannot resolve late-loaded target '%s' without path-qualified module!symbol scope on this build\n",
                                  resolved_targets[i].name);
                    resolved_targets[i].terminal = TRUE;
                    continue;
                }
            }
            resolved_targets[i].selector_applicable = TRUE;
            needs_selector_resolution = TRUE;
        }
    }

    if (needs_selector_resolution) {
        selector_resolutions = g_try_new0(PeakTargetResolveRequest,
                                          target_count);
    }
    if (selector_resolutions != NULL) {
        for (size_t i = 0; i < target_count; i++) {
            if (!resolved_targets[i].selector_applicable) {
                continue;
            }
            const gboolean restrict_to_owner =
                resolved_targets[i].ordinary_symbol_fallback ||
                resolved_targets[i].owned_selector;
            selector_resolutions[i] = (PeakTargetResolveRequest){
                .selector = resolved_targets[i].name,
                .module_path = restrict_to_owner ? request->filename : NULL,
                .allow_legacy_short = !resolved_targets[i].ordinary_symbol_fallback && configured_cxx_symbol_scan_enabled,
                .ordinary_first_match = resolved_targets[i].ordinary_symbol_fallback,
                .owned_module = restrict_to_owner ? request->module_token : NULL,
            };
        }
    }
#if defined(GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION) && \
    GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION >= 2
    /* A real selector batch must see the module whose completed dlopen queued
     * this request. Exact C hits never reach this path. */
    while (selector_resolutions != NULL && needs_selector_resolution) {
#ifdef PEAK_ENABLE_TEST_HOOKS
        atomic_fetch_add_explicit(&dynamic_attach_test_deferred_module_sync_drains,
                                  1, memory_order_relaxed);
#endif
        if (!gum_interceptor_peak_drain_deferred_module_sync()) {
            break;
        }
        if (!needs_explicit_selector_resolution) break;
    }
#endif
    for (size_t i = 0; selector_resolutions != NULL && i < target_count; i++) {
        if (selector_resolutions[i].selector != NULL) {
#ifdef PEAK_ENABLE_TEST_HOOKS
            atomic_fetch_add_explicit(
                &dynamic_attach_test_selector_resolver_batches, 1,
                memory_order_relaxed);
#endif
            peak_target_resolver_resolve_many(selector_resolutions, target_count);
            break;
        }
    }
    for (size_t i = 0; i < target_count; i++) {
        if (selector_resolutions != NULL &&
            selector_resolutions[i].selector != NULL) {
            PeakTargetResolution* resolution = &selector_resolutions[i].resolution;
            PeakTargetResolveResult result = selector_resolutions[i].result;
#if defined(GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION) && \
    GUM_PEAK_DEFERRED_MODULE_SYNC_API_VERSION >= 5
            /* A completed dlopen may precede publication in Gum's registry.
             * Keep explicit module!symbol requests as well as ordinary misses
             * pending until their owner is visible. A visible owner rejected by
             * the path filter completes this request for a future provider. */
            if (!selector_resolutions[i].module_seen &&
                !selector_resolutions[i].owned_module_seen &&
                gum_interceptor_peak_deferred_module_sync_available()) {
#if defined(__linux__)
                Lmid_t namespace_id;

                /* Isolated dlmopen owners never enter Gum's base-namespace
                 * registry; retaining them for another pass cannot help. */
                if (dlinfo(request->handle, RTLD_DI_LMID, &namespace_id) == 0 &&
                    namespace_id == LM_ID_BASE)
#endif
                    retry_later = TRUE;
            }
#endif

            if (result == PEAK_TARGET_RESOLVE_UNIQUE) {
                PeakTargetSymbolCandidate* candidate =
                    g_ptr_array_index(resolution->candidates, 0);
                if (peak_target_resolver_module_matches(
                        request->filename, candidate->module)) {
                    if (dlopen_interceptor_symbol_matches_candidate_module(
                            candidate->symbol_address, candidate, request)) {
                        resolved_targets[i].address = candidate->address;
                        resolved_targets[i].memory_range_start = candidate->symbol_address;
                        resolved_targets[i].memory_range_size = candidate->size;
                        if (!resolved_targets[i].ordinary_symbol_fallback)
                            resolved_targets[i].demangled =
                                peak_target_resolver_format_display_name(
                                    resolved_targets[i].name,
                                    candidate->demangled);
                    }
                }
            } else if (result == PEAK_TARGET_RESOLVE_AMBIGUOUS) {
                peak_log_warn("[peak] ambiguous dynamic target selector '%s' (%u candidates in %s); use a full signature or exact mangled name with module!symbol\n",
                              resolved_targets[i].name,
                              resolution->candidates->len,
                              request->filename);
                for (gsize candidate_index = 0;
                     candidate_index < resolution->candidates->len;
                     candidate_index++) {
                    const PeakTargetSymbolCandidate* candidate =
                        g_ptr_array_index(resolution->candidates,
                                          candidate_index);
                    peak_log_info(
                        "address=%p module=%s mangled=%s demangled=%s\n",
                        candidate->address,
                        candidate->module,
                        candidate->mangled,
                        candidate->demangled);
                }
                resolved_targets[i].terminal = TRUE;
            } else if (result == PEAK_TARGET_RESOLVE_INVALID) {
                g_printerr("[peak] invalid dynamic target selector; refusing to attach: %s\n",
                           resolved_targets[i].name);
                resolved_targets[i].terminal = TRUE;
            }
        }
        if (resolved_targets[i].name != NULL) {
            /*
             * Treat a NULL symbol address as unresolved. Querying the loader
             * error state here can enter locale and environment machinery
             * under heavy concurrent loader activity, widening a harmless
             * miss into the crash surface
             * observed at scale.
             */
            if (resolved_targets[i].address != NULL) {
                resolved_count++;
                if (i < dlopen_fftw_scope_target_count &&
                    dlopen_fftw_scope_targets != NULL &&
                    dlopen_fftw_scope_targets[i]) {
                    resolved_fftw_from_handle = TRUE;
                }
            }
        }
    }
    for (size_t i = 0; selector_resolutions != NULL && i < target_count; i++) {
        peak_target_resolution_clear(&selector_resolutions[i].resolution);
    }
    g_free(selector_resolutions);

    if (resolved_count == 0) {
        goto publish_resolved_targets;
    }

    use_batch = FALSE;
    batch_capacity = 1;
    if (resolved_count > 1 &&
        peak_detach_controller_strict_batch_supported()) {
        size_t max_batch_capacity =
            peak_detach_controller_max_batch_requests();
        if (max_batch_capacity > 1) {
            use_batch = TRUE;
            batch_capacity = resolved_count < max_batch_capacity
                ? resolved_count
                : max_batch_capacity;
        }
    }
    attach_candidates =
        g_try_new0(PeakDlopenAttachCandidate, batch_capacity);
    mutation_requests = g_try_new0(PeakDetachRequest, batch_capacity);
    if (use_batch) {
        batch_results = g_try_new0(PeakDetachBatchResult, batch_capacity);
        attach_statuses = g_try_new0(GumAttachReturn, batch_capacity);
    }
    if (attach_candidates == NULL || mutation_requests == NULL ||
        (use_batch && (batch_results == NULL || attach_statuses == NULL))) {
        g_free(attach_statuses);
        g_free(batch_results);
        g_free(mutation_requests);
        g_free(attach_candidates);
        gum_interceptor_unignore_current_thread(target_interceptor);
        peak_general_listener_fast_unignore_current_thread();
        dlopen_interceptor_release_resolved_targets(resolved_targets,
                                                    target_count);
        return PEAK_DLOPEN_ATTACH_DONE;
    }

publish_resolved_targets:
#ifdef PEAK_HAVE_FORK_PROFILE
    /* Preserve the drain's publication order. Acquire the module gate before
     * the listener mutex so fork can take the mutex while module sync waits
     * for the loader. Runtime CPU transitions try the gate without waiting. */
    if (resolved_count != 0)
        peak_gum_module_mutation_begin();
#endif
    peak_general_listener_controller_lock();
    if (interceptor != target_interceptor ||
        hook_address == NULL ||
        array_listener == NULL ||
        peak_hook_strings == NULL ||
        peak_demangled_strings == NULL ||
        peak_hook_address_count < target_count) {
        peak_general_listener_controller_unlock();
#ifdef PEAK_HAVE_FORK_PROFILE
        if (resolved_count != 0)
            peak_gum_module_mutation_end();
#endif
        gum_interceptor_unignore_current_thread(target_interceptor);
        peak_general_listener_fast_unignore_current_thread();
        g_free(attach_statuses);
        g_free(batch_results);
        g_free(mutation_requests);
        g_free(attach_candidates);
        dlopen_interceptor_release_resolved_targets(resolved_targets,
                                                    target_count);
        return PEAK_DLOPEN_ATTACH_DONE;
    }

    for (size_t i = 0; i < target_count; i++) {
        if (resolved_targets[i].terminal &&
            dlopen_interceptor_target_is_unresolved_unlocked(i)) {
            peak_demangled_strings[i] = g_strdup(resolved_targets[i].name);
            dlopen_interceptor_mark_target_resolved_unlocked(i);
            continue;
        }
        if (hook_address[i] != NULL || array_listener[i] != NULL ||
            peak_demangled_strings[i] != NULL) {
            continue;
        }
        if (peak_hook_strings[i] != resolved_targets[i].name) {
            continue;
        }

        gpointer dynamic_hook_address = resolved_targets[i].address;
        if (dynamic_hook_address == NULL) {
            continue;
        }

        gboolean duplicate_address = FALSE;
        for (size_t j = 0; j < candidate_count; j++) {
            if (mutation_requests[j].function_address ==
                dynamic_hook_address) {
                duplicate_address = TRUE;
                break;
            }
        }
        if (!duplicate_address) {
            for (size_t j = 0; j < target_count; j++) {
                if (hook_address[j] == dynamic_hook_address &&
                    array_listener[j] != NULL) {
                    duplicate_address = TRUE;
                    break;
                }
            }
        }
        if (duplicate_address) {
            peak_demangled_strings[i] = g_strdup(peak_hook_strings[i]);
            dlopen_interceptor_mark_target_resolved_unlocked(i);
            peak_log_debug("[peak] skipping duplicate dynamic target %s at %p\n",
                           peak_hook_strings[i],
                           dynamic_hook_address);
            continue;
        }

        if (!dlopen_interceptor_initialize_attach_candidate(
                i,
                dynamic_hook_address,
                resolved_targets[i].demangled,
                target_interceptor,
                &attach_candidates[candidate_count],
                &mutation_requests[candidate_count])) {
            continue;
        }
        candidate_count++;

        if (candidate_count == batch_capacity) {
            dlopen_interceptor_attach_candidates(
                attach_candidates,
                mutation_requests,
                batch_results,
                attach_statuses,
                candidate_count,
                use_batch,
                FALSE,
                &retained_handle_for_hooks,
                &retry_later);
            candidate_count = 0;
        }
    }

    if (candidate_count > 0) {
        dlopen_interceptor_attach_candidates(
            attach_candidates,
            mutation_requests,
            batch_results,
            attach_statuses,
            candidate_count,
            use_batch,
            FALSE,
            &retained_handle_for_hooks,
            &retry_later);
        candidate_count = 0;
    }
    if ((request->scope == PEAK_DLOPEN_ATTACH_FFTW_ONLY ||
         request->scope == PEAK_DLOPEN_ATTACH_ALL) &&
        !retry_later &&
        peak_hook_address_count == target_count &&
        resolved_fftw_from_handle) {
        /*
         * This provider's complete scan reached terminal outcomes.  A Gum
         * signature failure remains unresolved globally so another provider
         * may satisfy it, but this same retained module need not be scanned
         * again. Retryable controller outcomes never get here.
         */
        completed_fftw_scan = TRUE;
    }
    for (size_t i = 0; i < target_count; ++i) {
        if (resolved_targets[i].memory_range_start != NULL &&
            (hook_address[i] != resolved_targets[i].address ||
             array_listener[i] == NULL)) {
            resolved_targets[i].memory_range_start = NULL;
        }
    }
    dlopen_interceptor_refresh_unresolved_non_fftw_unlocked();
    peak_general_listener_controller_unlock();
    for (size_t i = 0; i < target_count; ++i) {
        if (resolved_targets[i].memory_range_start != NULL) {
            peak_memory_register_target_range(resolved_targets[i].name,
                                              resolved_targets[i].memory_range_start,
                                              resolved_targets[i].memory_range_size,
                                              request->filename);
        }
    }
#ifdef PEAK_HAVE_FORK_PROFILE
    if (resolved_count != 0)
        peak_gum_module_mutation_end();
#endif
    gum_interceptor_unignore_current_thread(target_interceptor);
    peak_general_listener_fast_unignore_current_thread();
    g_free(attach_statuses);
    g_free(batch_results);
    g_free(mutation_requests);
    g_free(attach_candidates);
    dlopen_interceptor_release_resolved_targets(resolved_targets,
                                                target_count);

    if (retained_handle_for_hooks && retry_later) {
        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        dynamic_attach_partial_success_count++;
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        /*
         * A single queue-owned reference can safely serve both the attached
         * hooks and later retries. Transfer its eventual close to the retained
         * handle set instead of reopening the module from the controller.
         */
        dlopen_interceptor_retain_dynamic_handle(request, FALSE);
    } else if (retained_handle_for_hooks || request->handle_retained) {
        dlopen_interceptor_retain_dynamic_handle(request,
                                                 completed_fftw_scan);
    }
    if (retry_later) {
        return PEAK_DLOPEN_ATTACH_RETRY;
    }
    return PEAK_DLOPEN_ATTACH_DONE;
}

#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
typedef struct {
    ElfW(Addr) load_address;
    char path[];
} PeakStartupModule;

static int
dlopen_interceptor_snapshot_startup_module(struct dl_phdr_info* info,
                                           size_t size, void* data)
{
    (void)size;
    const char* path = info->dlpi_name;
    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    size_t path_size = strlen(path) + 1;
    PeakStartupModule* entry = g_malloc(sizeof(*entry) + path_size);
    entry->load_address = info->dlpi_addr;
    memcpy(entry->path, path, path_size);
    g_ptr_array_add(data, entry);
    return 0;
}

static GArray*
dlopen_interceptor_collect_startup_requests(void)
{
    GArray* requests = g_array_new(FALSE, FALSE,
                                   sizeof(PeakDlopenDynamicAttachRequest));
    GPtrArray* modules = g_ptr_array_new_with_free_func(g_free);
    GHashTable* seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    dl_iterate_phdr(dlopen_interceptor_snapshot_startup_module, modules);
    for (guint i = 0; i < modules->len; i++) {
        const PeakStartupModule* module = g_ptr_array_index(modules, i);
        PeakDlopenDynamicAttachRequest request = {
            .binding_flags = RTLD_LAZY,
            .scope = PEAK_DLOPEN_ATTACH_ALL,
            .state = PEAK_DLOPEN_REQUEST_READY,
            .handle_owned = TRUE,
        };
        gum_interceptor_ignore_current_thread(dlopen_interceptor);
        request.handle = dlopen(module->path, RTLD_LAZY | RTLD_NOLOAD);
        gum_interceptor_unignore_current_thread(dlopen_interceptor);
        if (request.handle == NULL) {
            continue;
        }
        long namespace_id;
        if (dlopen_interceptor_loaded_module_identity(
                request.handle, module->path, &request.filename,
                &request.module_token, &namespace_id) &&
            namespace_id == LM_ID_BASE &&
            ((struct link_map*)request.module_token)->l_addr == module->load_address &&
            g_hash_table_add(seen, request.module_token)) {
            g_array_append_val(requests, request);
        } else {
            dlopen_interceptor_release_dynamic_attach_request(&request);
        }
    }
    g_hash_table_unref(seen);
    g_ptr_array_unref(modules);
    return requests;
}

static void
dlopen_interceptor_reconcile_startup_modules(GPtrArray* handles_to_close)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    GArray* requests = startup_reconcile_requests;
    startup_reconcile_requests = NULL;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    if (requests == NULL) {
        return;
    }

    /* Use the owned-request resolver without reserving a queue slot for every
     * image observed in the snapshot. Only a deferred retry needs a slot. */
    for (guint i = 0; i < requests->len; i++) {
        PeakDlopenDynamicAttachRequest* request =
            &g_array_index(requests, PeakDlopenDynamicAttachRequest, i);
        PeakDlopenAttachResult result =
            dlopen_interceptor_attach_from_request(request, handles_to_close);
        if (result == PEAK_DLOPEN_ATTACH_RETRY &&
            dlopen_interceptor_requeue_dynamic_attach_request(request)) {
            continue;
        }
        void* handle_to_close =
            dlopen_interceptor_release_dynamic_attach_request_metadata(request);
        if (handle_to_close != NULL) {
            g_ptr_array_add(handles_to_close, handle_to_close);
        }
    }
    g_array_unref(requests);
}
#endif

static void
dlopen_interceptor_drain_dynamic_attach_queue_with_budget(size_t max_requests)
{
    size_t drained = 0;
    size_t initial_queue_length = 0;
    size_t drain_limit;
    GPtrArray* handles_to_close;
    PeakDlopenDynamicAttachRequest request = { 0 };

    if (dynamic_attach_drain_reentrant) {
        return;
    }

    if (!dlopen_interceptor_begin_dynamic_attach_drain(&initial_queue_length)) {
        return;
    }

#ifdef PEAK_ENABLE_TEST_HOOKS
    pthread_mutex_lock(&dynamic_attach_test_callback_mutex);
    while (dynamic_attach_test_hold_drain) {
        dynamic_attach_test_drain_is_waiting = TRUE;
        pthread_cond_broadcast(&dynamic_attach_test_callback_cond);
        pthread_cond_wait(&dynamic_attach_test_callback_cond,
                          &dynamic_attach_test_callback_mutex);
    }
    dynamic_attach_test_drain_is_waiting = FALSE;
    pthread_mutex_unlock(&dynamic_attach_test_callback_mutex);
#endif

    drain_limit = initial_queue_length;
    if (max_requests != 0 && max_requests < drain_limit) {
        drain_limit = max_requests;
    }

    handles_to_close = g_ptr_array_new();
    dynamic_attach_drain_reentrant = TRUE;
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
    dlopen_interceptor_reconcile_startup_modules(handles_to_close);
#endif
    while (drained < drain_limit &&
           dlopen_interceptor_pop_dynamic_attach_request(&request)) {
        PeakDlopenAttachResult result =
            dlopen_interceptor_attach_from_request(&request, handles_to_close);
        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        dynamic_attach_drain_count++;
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        if (result == PEAK_DLOPEN_ATTACH_RETRY &&
            dlopen_interceptor_requeue_dynamic_attach_request(&request)) {
            drained++;
            continue;
        }
        void* handle_to_close =
            dlopen_interceptor_release_dynamic_attach_request_metadata(
                &request);
        if (handle_to_close != NULL) {
            g_ptr_array_add(handles_to_close, handle_to_close);
        }
        drained++;
    }
    dynamic_attach_drain_reentrant = FALSE;

    dlopen_interceptor_end_dynamic_attach_drain();

    /*
     * A final dlclose may run arbitrary DSO destructors. Those destructors can
     * call dlopen themselves or start another loader thread. Never run them
     * while callback admission is closed by dynamic_attach_drain_active, or a
     * destructor can wait forever for this same controller to end the drain.
     * Keeping the close observable also preserves genuine dynamic loads
     * initiated by application destructors.
     */
    for (guint i = 0; i < handles_to_close->len; i++) {
        (void)dlopen_interceptor_internal_dlclose(
            g_ptr_array_index(handles_to_close, i));
    }
    g_ptr_array_free(handles_to_close, TRUE);
}

void
dlopen_interceptor_drain_dynamic_attach_queue(void)
{
#ifdef PEAK_ENABLE_TEST_HOOKS
    gboolean skip_for_test;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    skip_for_test =
        dynamic_attach_test_manual_drain && !dynamic_attach_test_explicit_drain;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    if (skip_for_test) {
        return;
    }
#endif

    dlopen_interceptor_drain_dynamic_attach_queue_with_budget(
        PEAK_DLOPEN_DYNAMIC_ATTACH_DRAIN_BUDGET);
}

void
dlopen_interceptor_enable_dynamic_attach(void)
{
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
    gboolean collect = FALSE;
#endif
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    if (dynamic_attach_state != PEAK_DLOPEN_CONTROLLER_SHUTTING_DOWN &&
        dlopen_interceptor != NULL &&
        dlopen_hook_address != NULL &&
        dlopen_listener != NULL &&
        dlopen_listener_attached &&
        dlclose_hook_address != NULL &&
        original_dlclose != NULL &&
        dlclose_guard_replaced &&
        dynamic_attach_ownership_thread_started &&
        dynamic_attach_ownership_thread_running) {
        atomic_store_explicit(&dlopen_listener_owner_pid,
                              getpid(),
                              memory_order_release);
        atomic_store_explicit(&dlclose_guard_owner_pid,
                              getpid(),
                              memory_order_release);
        dynamic_attach_state = PEAK_DLOPEN_CONTROLLER_OPEN;
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
        startup_reconcile_collecting = TRUE;
        active_dynamic_attach_count++;
        collect = TRUE;
#endif
    }
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
    if (collect) {
        /* Loader calls may run constructors already in flight. Snapshot and
         * pin with callback admission open and no active controller drain. */
        GArray* requests = dlopen_interceptor_collect_startup_requests();
        pthread_mutex_lock(&dynamic_attach_gate_mutex);
        startup_reconcile_requests = requests;
        startup_reconcile_collecting = FALSE;
        active_dynamic_attach_count--;
        pthread_cond_broadcast(&dynamic_attach_gate_cond);
        pthread_mutex_unlock(&dynamic_attach_gate_mutex);
        peak_general_listener_controller_wake();
    }
#endif
}

gboolean
dlopen_interceptor_shutdown_dynamic_attach(void)
{
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    atomic_store_explicit(&dlopen_listener_owner_pid,
                          0,
                          memory_order_release);
    dynamic_attach_state = PEAK_DLOPEN_CONTROLLER_SHUTTING_DOWN;
    pthread_cond_broadcast(&dynamic_attach_gate_cond);
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    if (!dlopen_interceptor_wait_for_dynamic_attach_idle()) {
        g_printerr("[peak] dlopen dynamic attach drain timed out; leaving dlopen interceptor state alive\n");
        dlopen_interceptor_trace_counters("shutdown-dynamic-timeout");
        return FALSE;
    }
    if (!dlopen_interceptor_wait_for_callbacks_idle()) {
        g_printerr("[peak] dlopen callback drain timed out with %u active callbacks; leaving dlopen interceptor state alive\n",
                   dlopen_interceptor_active_callback_count());
        dlopen_interceptor_trace_counters("shutdown-callback-timeout");
        return FALSE;
    }
    if (!dlopen_interceptor_wait_for_pending_ownership_idle()) {
        g_printerr("[peak] dlopen ownership handoff timed out; leaving loader support hooks alive\n");
        dlopen_interceptor_trace_counters("shutdown-ownership-timeout");
        return FALSE;
    }

    atomic_store_explicit(&dlclose_guard_owner_pid,
                          0,
                          memory_order_release);
    dlopen_interceptor_stop_ownership_thread();
    dlopen_interceptor_discard_dynamic_attach_queue();
    dlopen_interceptor_trace_counters("shutdown");
    return TRUE;
}

void
dlopen_interceptor_release_retained_dynamic_handles(void)
{
    GPtrArray* retained_handles = NULL;
    GHashTable* completed_fftw_modules = NULL;

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    retained_handles = dynamic_attach_retained_handles;
    dynamic_attach_retained_handles = NULL;
    completed_fftw_modules = dlopen_completed_fftw_modules;
    dlopen_completed_fftw_modules = NULL;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    if (completed_fftw_modules != NULL) {
        g_hash_table_unref(completed_fftw_modules);
    }
    if (retained_handles != NULL) {
        g_ptr_array_free(retained_handles, TRUE);
    }
    dlopen_interceptor_trace_counters("release-retained-handles");
}

typedef struct {
    const char* filename;
    int binding_flags;
    gboolean callback_admitted;
    int previous_cancel_state;
} PeakDlopenInvocationData;

static gboolean
dlopen_interceptor_callback_is_admitted(void)
{
    pid_t owner = atomic_load_explicit(&dlopen_listener_owner_pid,
                                       memory_order_acquire);
    return owner != 0 && getpid() == owner;
}

#ifdef PEAK_ENABLE_TEST_HOOKS
gboolean
dlopen_interceptor_test_callback_is_admitted(void)
{
    return dlopen_interceptor_callback_is_admitted();
}

gboolean
dlopen_interceptor_test_shutdown_dynamic_attach(void)
{
    return dlopen_interceptor_shutdown_dynamic_attach();
}

gboolean
dlopen_interceptor_test_dettach(void)
{
    return dlopen_interceptor_dettach();
}
#endif

static void
dlopen_interceptor_on_enter(GumInvocationContext* context, gpointer user_data)
{
    PeakDlopenInvocationData* invocation =
        GUM_IC_GET_INVOCATION_DATA(context, PeakDlopenInvocationData);
    const char* filename =
        gum_invocation_context_get_nth_argument(context, 0);
    int flags = GPOINTER_TO_INT(
        gum_invocation_context_get_nth_argument(context, 1));

    (void)user_data;
    invocation->filename = NULL;
    invocation->binding_flags = RTLD_LAZY;
    invocation->callback_admitted = FALSE;
    invocation->previous_cancel_state = PTHREAD_CANCEL_ENABLE;
    if (!dlopen_interceptor_callback_is_admitted()) {
        return;
    }
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE,
                               &invocation->previous_cancel_state) != 0) {
        return;
    }
    if (!dlopen_interceptor_begin_callback()) {
        (void)pthread_setcancelstate(invocation->previous_cancel_state, NULL);
        return;
    }
    invocation->callback_admitted = TRUE;
    /* The application must keep the dlopen argument valid until it returns. */
    invocation->filename = filename;
    invocation->binding_flags = flags & (RTLD_LAZY | RTLD_NOW);
    if (invocation->binding_flags == 0) {
        invocation->binding_flags = RTLD_LAZY;
    }
}

static void
dlopen_interceptor_on_leave(GumInvocationContext* context, gpointer user_data)
{
    PeakDlopenInvocationData* invocation =
        GUM_IC_GET_INVOCATION_DATA(context, PeakDlopenInvocationData);
    void* handle = gum_invocation_context_get_return_value(context);
    uint64_t ownership_ticket = 0;

    (void)user_data;
    if (!invocation->callback_admitted) {
        return;
    }

#ifdef PEAK_ENABLE_TEST_HOOKS
    dlopen_interceptor_test_wait_at_callback_barrier();
#endif

    if (handle != NULL && invocation->filename != NULL) {
        PeakDlopenUnresolvedCounts unresolved =
            dlopen_interceptor_unresolved_counts();
        PeakDlopenAttachScope scope = PEAK_DLOPEN_ATTACH_ALL;

        if (unresolved.fftw == 0 && unresolved.non_fftw > 0) {
            scope = PEAK_DLOPEN_ATTACH_NON_FFTW_ONLY;
        }
        if (unresolved.fftw > 0 || unresolved.non_fftw > 0) {
            /*
             * Publish a borrowed handoff. The ownership thread pins it
             * asynchronously; a racing application dlclose transfers its
             * existing reference without waiting. No dynamic-loader API is
             * reachable from this Gum callback.
             */
            ownership_ticket =
                dlopen_interceptor_enqueue_dynamic_attach_request(
                    handle,
                    invocation->filename,
                    invocation->binding_flags,
                    scope);
        }

        (void)ownership_ticket;
    }

    invocation->filename = NULL;
    invocation->callback_admitted = FALSE;
    gboolean should_wake = dlopen_interceptor_end_callback();
    if (should_wake) {
        /*
         * Wake only after active_dlopen_callback_count is decremented, so the
         * controller cannot overlap loader work with this callback.
         */
        peak_general_listener_controller_wake();
    }
    (void)pthread_setcancelstate(invocation->previous_cancel_state, NULL);
}

int dlopen_interceptor_attach()
{
    GumAttachReturn attach_status = GUM_ATTACH_WRONG_SIGNATURE;
    GumReplaceReturn replace_status = GUM_REPLACE_WRONG_SIGNATURE;
    gboolean startup_attach_can_skip_stop;
    dlopen_interceptor_init_runtime_config();
    dlopen_interceptor = gum_interceptor_obtain();
    dlopen_hook_address = peak_general_listener_find_function("dlopen");
    dlclose_hook_address = peak_general_listener_find_function("dlclose");
    restored_dlclose = (PeakDlcloseFunction)dlclose_hook_address;
    dlopen_interceptor_initialize_fftw_target_scope();

    if (dlopen_hook_address == NULL || dlclose_hook_address == NULL) {
        g_object_unref(dlopen_interceptor);
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        dlopen_interceptor_reset_fftw_target_scope();
        return attach_status;
    }
    if (!peak_general_listener_attach_target_is_supported("dlopen",
                                                          dlopen_hook_address)) {
        g_printerr("[peak] skipping dlopen Gum listener: unsupported target prologue\n");
        g_object_unref(dlopen_interceptor);
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        dlopen_interceptor_reset_fftw_target_scope();
        return attach_status;
    }
    if (!peak_general_listener_support_attach_target_is_supported(
            "dlclose",
            dlclose_hook_address)) {
        g_printerr("[peak] skipping dynamic loader listener: unsupported dlclose target prologue\n");
        g_object_unref(dlopen_interceptor);
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        dlopen_interceptor_reset_fftw_target_scope();
        return attach_status;
    }

    dlopen_listener = gum_make_call_listener(dlopen_interceptor_on_enter,
                                              dlopen_interceptor_on_leave,
                                              NULL,
                                              NULL);
    if (dlopen_listener == NULL) {
        g_object_unref(dlopen_interceptor);
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        dlopen_interceptor_reset_fftw_target_scope();
        return attach_status;
    }
    startup_attach_can_skip_stop =
        peak_general_listener_startup_attach_can_skip_stop();

    PeakDetachRequest mutation_request = {
        .hook_id = 0,
        .symbol_name = "dlopen",
        .function_address = dlopen_hook_address,
        .interceptor = dlopen_interceptor,
        .listener = dlopen_listener,
        .operation = PEAK_DETACH_OPERATION_ATTACH
    };
    PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;

    /*
     * Install this startup-only listener during PEAK activation. That is
     * normally before PMPI_Init, or after it when post-init activation is
     * explicitly selected. Runtime dynamic target mutations still use the
     * controller protocol after peer threads exist.
     */
    peak_gum_module_mutation_begin();
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_prepare_hook_mutation(&mutation_request,
                                                      &detach_status)) {
        g_printerr("[peak] skipping dlopen Gum listener: %s\n",
                   peak_detach_controller_status_string(detach_status));
        g_object_unref(dlopen_listener);
        g_object_unref(dlopen_interceptor);
        dlopen_listener = NULL;
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        dlopen_interceptor_reset_fftw_target_scope();
        peak_gum_module_mutation_end();
        return attach_status;
    }

    if (peak_detach_controller_current_mutation_uses_physical_patch()) {
        attach_status = GUM_ATTACH_OK;
    } else {
    gum_interceptor_begin_transaction(dlopen_interceptor);
    attach_status = gum_interceptor_attach(dlopen_interceptor,
                                           dlopen_hook_address,
                                           dlopen_listener,
                                           NULL);
    gum_interceptor_end_transaction(dlopen_interceptor);
    }
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_finish_hook_mutation(&mutation_request,
                                                     &detach_status)) {
        peak_detach_controller_abort_after_failed_finish("dlopen attach finish",
                                                        detach_status);
    }
    peak_gum_module_mutation_end();
    if (attach_status != GUM_ATTACH_OK) {
        g_object_unref(dlopen_listener);
        g_object_unref(dlopen_interceptor);
        dlopen_listener = NULL;
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        original_dlclose = NULL;
        atomic_store_explicit(&dlopen_listener_owner_pid,
                              0,
                              memory_order_release);
        dlopen_interceptor_reset_fftw_target_scope();
        return attach_status;
    }
    dlopen_listener_attached = TRUE;

    PeakDetachRequest replace_request = {
        .hook_id = 0,
        .symbol_name = "dlclose",
        .function_address = dlclose_hook_address,
        .interceptor = dlopen_interceptor,
        .listener = NULL,
        .operation = PEAK_DETACH_OPERATION_REPLACE,
        .replacement_function = (gpointer)&dlopen_interceptor_guarded_dlclose,
        .original_function = (gpointer*)&original_dlclose
    };
    detach_status = PEAK_DETACH_STATUS_ERROR;
    peak_gum_module_mutation_begin();
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_prepare_hook_mutation(&replace_request,
                                                      &detach_status)) {
        g_printerr("[peak] unable to install dlclose ownership guard: %s\n",
                   peak_detach_controller_status_string(detach_status));
        peak_gum_module_mutation_end();
        goto rollback_dlopen_listener;
    }
    if (peak_detach_controller_current_mutation_uses_physical_patch()) {
        replace_status = GUM_REPLACE_OK;
    } else {
    gum_interceptor_begin_transaction(dlopen_interceptor);
    replace_status =
        gum_interceptor_replace_fast(
            dlopen_interceptor,
            dlclose_hook_address,
            (gpointer)&dlopen_interceptor_guarded_dlclose,
            (gpointer*)&original_dlclose,
            NULL);
    gum_interceptor_end_transaction(dlopen_interceptor);
    }
    if (!startup_attach_can_skip_stop &&
        !peak_detach_controller_finish_hook_mutation(&replace_request,
                                                     &detach_status)) {
        peak_detach_controller_abort_after_failed_finish(
            "dlclose replace finish",
            detach_status);
    }
    peak_gum_module_mutation_end();
    if (replace_status == GUM_REPLACE_OK) {
        dlclose_guard_replaced = TRUE;
        atomic_store_explicit(&dlclose_guard_install_pid,
                              getpid(),
                              memory_order_release);
        atomic_store_explicit(&dlclose_guard_route_state,
                              PEAK_DLCLOSE_GUARD_ROUTED,
                              memory_order_seq_cst);
        /*
         * Preserve the startup single-thread proof through both Gum
         * mutations. The broker is started only after the entry patches are
         * fully published and remains unreachable until admission opens.
         */
        if (dlopen_interceptor_start_ownership_thread()) {
            return attach_status;
        }
        g_printerr("[peak] unable to start dlopen ownership broker\n");
        goto rollback_dlclose_guard;
    }

    g_printerr("[peak] unable to install dlclose ownership guard, status=%d\n",
               replace_status);
    goto rollback_dlopen_listener;

rollback_dlclose_guard:
#ifdef PEAK_ATTACH_RUNTIME
    peak_log_warn("[peak] dlopen broker startup failed; retaining resident support hooks and metadata\n");
    return GUM_ATTACH_WRONG_SIGNATURE;
#endif
    replace_request.operation = PEAK_DETACH_OPERATION_REVERT;
    detach_status = PEAK_DETACH_STATUS_ERROR;
    if (!dlopen_interceptor_revert_dlclose_guard(
            &replace_request,
            startup_attach_can_skip_stop,
            "dlclose rollback finish",
            &detach_status)) {
        g_printerr("[peak] dlclose ownership guard rollback was not proven safe: %s\n",
                   peak_detach_controller_status_string(detach_status));
        return GUM_ATTACH_WRONG_SIGNATURE;
    }

rollback_dlopen_listener:
#ifdef PEAK_ATTACH_RUNTIME
    peak_log_warn("[peak] dynamic-loader attach failed; retaining resident listener metadata\n");
    return GUM_ATTACH_WRONG_SIGNATURE;
#endif
    mutation_request.operation = PEAK_DETACH_OPERATION_SHUTDOWN;
    detach_status = PEAK_DETACH_STATUS_ERROR;
    peak_gum_module_mutation_begin();
    if (startup_attach_can_skip_stop ||
        dlopen_interceptor_prepare_hook_mutation_with_retry(
            &mutation_request,
            &detach_status)) {
        gum_interceptor_begin_transaction(dlopen_interceptor);
        gum_interceptor_detach(dlopen_interceptor, dlopen_listener);
        gum_interceptor_end_transaction(dlopen_interceptor);
        if (!startup_attach_can_skip_stop &&
            !peak_detach_controller_finish_hook_mutation(&mutation_request,
                                                         &detach_status)) {
            peak_detach_controller_abort_after_failed_finish(
                "dlopen rollback finish",
                detach_status);
        }
        peak_gum_module_mutation_end();
        dlopen_listener_attached = FALSE;
        if (!dlopen_interceptor_flush_teardown()) {
            g_printerr("[peak] dlopen listener rollback did not flush; preserving Gum state\n");
            return GUM_ATTACH_WRONG_SIGNATURE;
        }
        g_object_unref(dlopen_listener);
        g_object_unref(dlopen_interceptor);
        dlopen_listener = NULL;
        dlopen_interceptor = NULL;
        dlopen_hook_address = NULL;
        dlclose_hook_address = NULL;
        original_dlclose = NULL;
        dlopen_interceptor_reset_fftw_target_scope();
    } else {
        g_printerr("[peak] dlopen listener rollback was not proven safe: %s\n",
                   peak_detach_controller_status_string(detach_status));
        peak_gum_module_mutation_end();
    }
    return GUM_ATTACH_WRONG_SIGNATURE;
}

gboolean dlopen_interceptor_dettach()
{
#ifdef PEAK_ATTACH_RUNTIME
    /* Existing threads can still own Gum invocations during process exit.
     * Close loader admission and drain the broker, retaining reachable Gum
     * metadata and the dlclose trampoline with the resident attach image. */
    return dlopen_interceptor_shutdown_dynamic_attach();
#endif
    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    atomic_store_explicit(&dlopen_listener_owner_pid,
                          0,
                          memory_order_release);
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);
    if (dlopen_interceptor != NULL &&
        dlopen_hook_address != NULL &&
        dlopen_listener != NULL &&
        dlopen_listener_attached) {
        PeakDetachRequest mutation_request = {
            .hook_id = 0,
            .symbol_name = "dlopen",
            .function_address = dlopen_hook_address,
            .interceptor = dlopen_interceptor,
            .listener = dlopen_listener,
            .operation = PEAK_DETACH_OPERATION_SHUTDOWN
        };
        PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;

        peak_gum_module_mutation_begin();
        if (!dlopen_interceptor_prepare_hook_mutation_with_retry(
                &mutation_request,
                &detach_status)) {
            g_printerr("[peak] skipping dlopen Gum listener detach: %s\n",
                       peak_detach_controller_status_string(detach_status));
            peak_gum_module_mutation_end();
            return FALSE;
        }
        gum_interceptor_begin_transaction(dlopen_interceptor);
        gum_interceptor_detach(dlopen_interceptor, dlopen_listener);
        gum_interceptor_end_transaction(dlopen_interceptor);
        if (!peak_detach_controller_finish_hook_mutation(&mutation_request,
                                                         &detach_status)) {
            peak_detach_controller_abort_after_failed_finish("dlopen detach finish",
                                                            detach_status);
        }
        peak_gum_module_mutation_end();
        dlopen_listener_attached = FALSE;
    }

    if (!dlopen_interceptor_shutdown_dynamic_attach()) {
        return FALSE;
    }

    if (dlopen_interceptor != NULL &&
        dlclose_hook_address != NULL &&
        original_dlclose != NULL &&
        dlclose_guard_replaced) {
        PeakDetachRequest revert_request = {
            .hook_id = 0,
            .symbol_name = "dlclose",
            .function_address = dlclose_hook_address,
            .interceptor = dlopen_interceptor,
            .listener = NULL,
            .operation = PEAK_DETACH_OPERATION_REVERT
        };
        PeakDetachStatus detach_status = PEAK_DETACH_STATUS_ERROR;

        if (!dlopen_interceptor_revert_dlclose_guard(
                &revert_request,
                FALSE,
                "dlclose revert finish",
                &detach_status)) {
            g_printerr("[peak] skipping dlclose ownership guard revert: %s\n",
                       peak_detach_controller_status_string(detach_status));
            return FALSE;
        }
    }

    if (!dlopen_interceptor_flush_teardown()) {
        g_printerr("[peak] dlopen interceptor teardown did not flush; leaving interceptor state alive\n");
        return FALSE;
    }
    if (dlopen_listener != NULL) {
        g_object_unref(dlopen_listener);
    }
    if (dlopen_interceptor != NULL) {
        g_object_unref(dlopen_interceptor);
    }

    pthread_mutex_lock(&dynamic_attach_gate_mutex);
    dynamic_attach_state = PEAK_DLOPEN_CONTROLLER_CLOSED;
    dynamic_attach_queue_head = 0;
    dynamic_attach_queue_tail = 0;
    dynamic_attach_queue_length = 0;
    pthread_mutex_unlock(&dynamic_attach_gate_mutex);

    dlopen_interceptor = NULL;
    dlopen_listener = NULL;
    dlopen_hook_address = NULL;
    dlclose_hook_address = NULL;
    original_dlclose = NULL;
    dlopen_listener_attached = FALSE;
    dlclose_guard_replaced = FALSE;
    atomic_store_explicit(&dlopen_listener_owner_pid,
                          0,
                          memory_order_release);
    atomic_store_explicit(&dlclose_guard_owner_pid,
                          0,
                          memory_order_release);
    atomic_store_explicit(&dynamic_attach_pending_ownership_count,
                          0,
                          memory_order_release);
    dlopen_interceptor_reset_fftw_target_scope();
    return TRUE;
}
