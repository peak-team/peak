#ifndef PEAK_GENERAL_LISTENER_INTERNAL_H
#define PEAK_GENERAL_LISTENER_INTERNAL_H

/**
 * @file general_listener_internal.h
 * @brief Internal entry points for listener startup and dynamic attachment.
 */

#include "general_listener.h"

typedef enum {
    PEAK_DYNAMIC_ATTACH_ATTACHED = 0,
    PEAK_DYNAMIC_ATTACH_NO_MATCH,
    PEAK_DYNAMIC_ATTACH_RETRY,
    PEAK_DYNAMIC_ATTACH_FAILED,
    PEAK_DYNAMIC_ATTACH_GENERATION_REFRESHED
} PeakDynamicAttachResult;

PeakDynamicAttachResult peak_general_listener_dynamic_attach_symbol(
    const char* symbol_name,
    gpointer symbol_address,
    gsize symbol_size,
    const char* provider_name,
    uint64_t provider_generation);

gboolean peak_general_listener_dynamic_symbol_matches_any_target(
    const char* symbol_name,
    const char* provider_name);

gboolean peak_general_listener_checkpoint_for_exec(
    unsigned long long checkpoint_index);

/**
 * Emits one frozen report under an explicit active-MPI-job output policy.
 *
 * An active MPI job requires launcher metadata for any no-more-MPI socket
 * path and host-disambiguates rank-local fallback when that metadata is
 * unavailable. Non-MPI callers use the public wrapper and preserve legacy
 * single-process naming. SIZE_MAX includes timing from every slot. An
 * explicit slot includes timing only from that slot and retired threads,
 * with atomic call counts still included for all slots.
 */
gboolean peak_general_listener_print_with_mpi_job_policy(
    PeakOutputAggregationMode aggregation_mode,
    gboolean active_mpi_job,
    gboolean* report_write_succeeded,
    size_t timing_slot);

void peak_general_listener_print_fork_child(size_t timing_slot);

/* Starts target lifecycle processing after startup-only Gum hooks are ready. */
gboolean peak_general_listener_controller_start(void);

#endif /* PEAK_GENERAL_LISTENER_INTERNAL_H */
