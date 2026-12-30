#ifndef PEAK_OUTPUT_IDENTITY_H
#define PEAK_OUTPUT_IDENTITY_H

/* Build a report filename from launcher metadata available before MPI init. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Capture the process session before any MPI initialization can occur. */
void peak_output_identity_initialize(void);

/* Absolute directory reserved for reports from fork children of this session.
 * NULL means no path is available. Safe to read after fork. */
const char* peak_output_identity_fork_directory(void);
/* Monotonic origin for the current process, reset on fork. */
uint64_t peak_output_identity_process_started_ns(void);
void peak_output_identity_note_fork_parent(void);
bool peak_output_identity_has_fork_children(void);
/* Called on the surviving thread during fork, before child profiling starts. */
void peak_output_identity_after_fork(pid_t parent_pid, pid_t child_pid,
                                      uint64_t started_ns);
bool peak_output_identity_is_fork_child(void);
bool peak_output_identity_fork_path(char* out, size_t out_size);

/* Create missing parent directories for an explicitly selected template. */
bool peak_output_identity_make_parent(const char* path);

/* Render a cached statistics checkpoint pathname without consulting getenv. */
enum PeakOutputCheckpointPath {
    PEAK_OUTPUT_CHECKPOINT_UNAVAILABLE = -1,
    PEAK_OUTPUT_CHECKPOINT_PREINIT = 0,
    PEAK_OUTPUT_CHECKPOINT_READY = 1,
};

/* PREINIT permits the raw legacy fallback; UNAVAILABLE must be skipped. */
int peak_output_identity_checkpoint_path(char* out,
                                         size_t out_size,
                                         unsigned long long checkpoint_index);

bool peak_output_identity_path(char* out,
                               size_t out_size,
                               const char* base,
                               const char* template_value,
                               const char* extension,
                               long rank);

#endif /* PEAK_OUTPUT_IDENTITY_H */
