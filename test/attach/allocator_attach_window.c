#include <assert.h>

#include "internal/allocator_attach_window.h"

static const PeakDetachRequest requests[] = {
    { .function_address = (void*)0x1000 },
    { .function_address = (void*)0x2000 },
};
static const PeakDetachFailureDetail live_entry = {
    "entry-patch-live-pc", 17, 0x100c, GUM_PEAK_MAX_PROLOGUE_SIZE,
};
static const PeakDetachFailureDetail* failure_detail;
static PeakDetachStatus initial_status;
static PeakDetachStatus unrelated_status;
static gboolean allow_second_attempt;
static unsigned attempts;
static unsigned sleeps;
static gboolean module_gate_held;

void gum_interceptor_peak_end_module_mutation(void)
{
    assert(module_gate_held);
    module_gate_held = FALSE;
}

void gum_interceptor_peak_begin_module_mutation(void)
{
    assert(!module_gate_held);
    module_gate_held = TRUE;
}

void g_usleep(gulong microseconds)
{
    assert(!module_gate_held);
    assert(attempts == 1 && microseconds > 0);
    sleeps++;
}

const PeakDetachFailureDetail* peak_detach_controller_last_failure_detail(void)
{
    return failure_detail;
}

gboolean
peak_detach_controller_prepare_hook_mutation_batch(
    const PeakDetachRequest* batch, size_t count, PeakDetachBatchResult* results,
    size_t* prepared_count, PeakDetachStatus* status)
{
    assert(module_gate_held && batch == requests);
    assert(count == G_N_ELEMENTS(requests));
    attempts++;
    *status = attempts == 2 && allow_second_attempt
        ? PEAK_DETACH_STATUS_SAFE : initial_status;
    gboolean ready = *status == PEAK_DETACH_STATUS_SAFE;
    *prepared_count = ready ? count : 0;
    results[0] = (PeakDetachBatchResult){ ready, ready, *status };
    results[1] = (PeakDetachBatchResult){
        ready, ready, ready ? PEAK_DETACH_STATUS_SAFE : unrelated_status,
    };
    return ready;
}

static void
check_attempts(const PeakDetachFailureDetail* detail, PeakDetachStatus first,
               PeakDetachStatus other, gboolean retry_can_succeed,
               unsigned expected_attempts, gboolean expected_success)
{
    failure_detail = detail;
    initial_status = first;
    unrelated_status = other;
    allow_second_attempt = retry_can_succeed;
    attempts = sleeps = 0;
    module_gate_held = TRUE;
    PeakDetachBatchResult results[G_N_ELEMENTS(requests)] = {0};
    size_t prepared_count = 0;
    PeakDetachStatus status;
    gboolean prepared = peak_allocator_prepare_attach_window(
        requests, G_N_ELEMENTS(requests), results, &prepared_count, &status);
    assert(module_gate_held && attempts == expected_attempts);
    assert(sleeps == expected_attempts - 1);
    assert(prepared == expected_success);
    assert(prepared_count == (expected_success ? G_N_ELEMENTS(requests) : 0));
    assert(status == (expected_success ? PEAK_DETACH_STATUS_SAFE : first));
}

int main(void)
{
    check_attempts(&live_entry, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_SAFE, TRUE, 2, TRUE);
    check_attempts(&live_entry, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_SAFE, FALSE, 2, FALSE);
    check_attempts(&live_entry, PEAK_DETACH_STATUS_ERROR,
                   PEAK_DETACH_STATUS_SAFE, TRUE, 1, FALSE);
    check_attempts(&live_entry, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_UNSUPPORTED, TRUE, 1, FALSE);
    check_attempts(NULL, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_SAFE, TRUE, 1, FALSE);
    PeakDetachFailureDetail wrong = live_entry;
    wrong.reason = NULL;
    check_attempts(&wrong, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_SAFE, TRUE, 1, FALSE);
    wrong.reason = "pc-unknown";
    check_attempts(&wrong, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_SAFE, TRUE, 1, FALSE);
    wrong = live_entry;
    wrong.pc = 0x200c;
    check_attempts(&wrong, PEAK_DETACH_STATUS_CLASSIFY_FAILED,
                   PEAK_DETACH_STATUS_SAFE, TRUE, 1, FALSE);
    check_attempts(NULL, PEAK_DETACH_STATUS_SAFE,
                   PEAK_DETACH_STATUS_SAFE, FALSE, 1, TRUE);
    return 0;
}
