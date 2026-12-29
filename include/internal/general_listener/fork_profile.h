#ifndef PEAK_FORK_PROFILE_H
#define PEAK_FORK_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__linux__) && !defined(PEAK_ATTACH_RUNTIME) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define PEAK_HAVE_FORK_PROFILE 1

extern bool peak_fork_child_active __attribute__((visibility("hidden")));

void peak_fork_profile_init(size_t count, char** names, unsigned interval_us,
                            double global_ratio, double cost_seconds);
/* In a fork child, return true when the call needs no timing callback. */
bool peak_fork_profile_try_count(size_t hook);
bool peak_fork_profile_enter(size_t hook);
void peak_fork_profile_leave(size_t hook, uint64_t start_ns, uint64_t end_ns);
void peak_fork_profile_finish(void);
void peak_fork_profile_early_child(void) __attribute__((visibility("hidden")));

#endif

#endif /* PEAK_FORK_PROFILE_H */
