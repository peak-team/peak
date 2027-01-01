#define _GNU_SOURCE
#define PEAK_DETACH_HELPER_PTRACE_STOP_WAIT_UNIT_TEST 1
#include "../../src/detach_helper.c"

/* A disposable direct child intentionally enters the release routine while
 * seized but still running. Native CI may forbid ptrace; that is a skip, not
 * a successful release. The deterministic unit covers refusal independently. */
int main(void)
{
#if defined(PTRACE_SEIZE) && defined(PTRACE_INTERRUPT)
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0)
        return 1;

    pid_t child = fork();
    if (child < 0) return 1;
    if (child == 0) {
        for (;;) pause();
    }

    int rc = 1;
    if (ptrace(PTRACE_SEIZE, child, NULL, NULL) != 0) {
        if (errno == EPERM || errno == EACCES)
            rc = 77;
        goto out;
    }
    for (int i = 0; i < 2; ++i) {
        int detail = 0;
        held_thread_count = 1;
        held_threads[0] = (PeakHeldThread){.tid=child, .pid=child, .attached=1};
        if (detach_held_threads(&detail) !=
                PEAK_DETACH_HELPER_STATUS_OK || held_thread_count != 0) {
            fprintf(stderr, "running tracee release failed: errno=%d retained=%zu\n",
                    detail, held_thread_count);
            goto out;
        }
        /* A second SEIZE is the kernel ownership witness. */
        if (ptrace(PTRACE_SEIZE, child, NULL, NULL) != 0) {
            perror("re-seize after release");
            goto out;
        }
    }
    {
        int detail = 0;
        held_thread_count = 1;
        held_threads[0] = (PeakHeldThread){.tid=child, .pid=child, .attached=1};
        if (detach_held_threads(&detail) ==
                PEAK_DETACH_HELPER_STATUS_OK && held_thread_count == 0)
            rc = 0;
    }
out:
    (void)kill(child, SIGKILL);
    (void)waitpid(child, NULL, 0);
    if (rc == 0) puts("native running tracee release and re-seize ok");
    return rc;
#else
    return 77;
#endif
}
