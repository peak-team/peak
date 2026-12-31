#ifndef PEAK_FORK_PROFILE_H
#define PEAK_FORK_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__linux__) && defined(__GLIBC__) && defined(PEAK_HAVE_GUM_PEAK_PC_API) && !defined(PEAK_ATTACH_RUNTIME) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define PEAK_HAVE_FORK_PROFILE 1

/* Never copy unused credit or let a chain of children accumulate
 * more than one heartbeat's allowance. Inputs are in seconds. */
static inline double
peak_fork_budget_reserve(double spent, double elapsed, double ratio, double interval)
{
    double excess = spent - elapsed * ratio;
    double cap = interval * ratio;
    return excess > 0.0 ? (excess < cap ? excess : cap) : 0.0;
}

bool peak_general_listener_prepare_fork(void);
void peak_general_listener_parent_after_fork(void);
bool peak_general_listener_after_fork(double parent_elapsed);
void peak_general_listener_child_trace(void);
__attribute__((visibility("hidden"))) void peak_fork_watch_thread_exit(void);
__attribute__((visibility("hidden"))) bool peak_fork_report_after_thread_exit(void);
__attribute__((visibility("hidden"))) bool peak_fork_report_immediate_exit(void);
__attribute__((visibility("hidden"))) void peak_gum_clear_reused_child_thread_context(void);

#endif

#endif /* PEAK_FORK_PROFILE_H */
