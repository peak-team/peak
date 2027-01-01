#ifndef PEAK_ALLOCATOR_ATTACH_WINDOW_H
#define PEAK_ALLOCATOR_ATTACH_WINDOW_H

#include <string.h>

#include "detach_controller.h"
#include "internal/gum_module_mutation.h"

static inline gboolean
peak_allocator_prepare_attach_window(const PeakDetachRequest* requests,
                                     size_t count,
                                     PeakDetachBatchResult* results,
                                     size_t* prepared_count,
                                     PeakDetachStatus* status)
{
    gboolean prepared = peak_detach_controller_prepare_hook_mutation_batch(
        requests, count, results, prepared_count, status);
#if defined(__linux__) && defined(PEAK_HAVE_GUM_PEAK_PC_API)
    if (prepared || *prepared_count != 0 ||
        *status != PEAK_DETACH_STATUS_CLASSIFY_FAILED)
        return prepared;

    const PeakDetachFailureDetail* detail =
        peak_detach_controller_last_failure_detail();
    if (detail == NULL || detail->reason == NULL ||
        strcmp(detail->reason, "entry-patch-live-pc") != 0 ||
        detail->tid <= 0 || detail->aux != GUM_PEAK_MAX_PROLOGUE_SIZE)
        return FALSE;

    size_t refusals = 0;
    for (size_t i = 0; i < count; ++i) {
        if (results[i].status == PEAK_DETACH_STATUS_SAFE)
            continue;

        uintptr_t entry = (uintptr_t)requests[i].function_address;
        if (++refusals != 1 ||
            results[i].status != PEAK_DETACH_STATUS_CLASSIFY_FAILED ||
            detail->pc < entry || detail->pc - entry >= detail->aux)
            return FALSE;
    }

    if (refusals != 1)
        return FALSE;

    /* The refused batch has released its peers and rolled back every stage.
     * Let the caller leave the allocator entry, then revalidate the full batch. */
    peak_gum_module_mutation_end();
    g_usleep(1000);
    peak_gum_module_mutation_begin();
    prepared = peak_detach_controller_prepare_hook_mutation_batch(
        requests, count, results, prepared_count, status);
#endif
    return prepared;
}

#endif /* PEAK_ALLOCATOR_ATTACH_WINDOW_H */
