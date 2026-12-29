#ifndef PEAK_FORK_PROFILE_H
#define PEAK_FORK_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__linux__) && defined(__GLIBC__) && defined(PEAK_HAVE_GUM_PEAK_PC_API) && !defined(PEAK_ATTACH_RUNTIME) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define PEAK_HAVE_FORK_PROFILE 1

bool peak_general_listener_prepare_fork(void);
void peak_general_listener_parent_after_fork(void);
bool peak_general_listener_after_fork(double parent_elapsed);
void peak_general_listener_child_trace(void);
__attribute__((visibility("hidden"))) bool peak_fork_report_immediate_exit(void);

#endif

#endif /* PEAK_FORK_PROFILE_H */
