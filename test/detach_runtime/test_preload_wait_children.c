#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

__attribute__((noinline, visibility("default")))
int peak_preload_wait_target(int value)
{
    volatile int result = value + 1;
    return result;
}

__attribute__((noinline, visibility("default")))
pid_t peak_preload_fork_target(void)
{
    /* Return through the hook's inherited leave path in the child. */
    pid_t child = fork();
    if (child == 0 && peak_preload_wait_target(41) != 42) {
        _exit(1);
    }
    return child;
}

int main(void)
{
    if (peak_preload_wait_target(41) != 42) {
        return 1;
    }

    pid_t child = peak_preload_fork_target();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (child == 0) {
        _exit(peak_preload_wait_target(41));
    }

    int status;
    pid_t reaped;
    do {
        reaped = waitpid(child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    if (reaped != child || !WIFEXITED(status) || WEXITSTATUS(status) != 42) {
        fprintf(stderr, "failed to reap the application child with exit status 42\n");
        return 1;
    }

    reaped = waitpid(-1, &status, WNOHANG);
    if (reaped != -1 || errno != ECHILD) {
        fprintf(stderr, "expected ECHILD after reaping the application child, got %ld (errno %d)\n",
                (long)reaped, errno);
        return 1;
    }

    return peak_preload_wait_target(42) == 43 ? 0 : 1;
}
