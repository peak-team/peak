#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Keep a relocatable entry on both Linux architectures. */
__attribute__((noinline, used, visibility("default")))
void peak_fork_controller_target(void)
{
    __asm__ volatile(".rept 16\n\tnop\n\t.endr" ::: "memory");
}

static double monotonic_seconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        abort();
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

static unsigned wait_for_parent_detach(void)
{
    const char* path = getenv("PEAK_DETACH_TRACE_PATH");
    const struct timespec poll_delay = {0, 2000000};
    const double deadline = monotonic_seconds() + 3.0;
    unsigned calls = 0;

    do {
        for (unsigned i = 0; i < 1024; ++i)
            peak_fork_controller_target();
        calls += 1024;
        FILE* trace = fopen(path, "r");
        if (trace != NULL) {
            char line[1024];
            while (fgets(line, sizeof(line), trace) != NULL) {
                if (strstr(line, ",peak_fork_controller_target,detach,success,1,safe,") != NULL) {
                    fclose(trace);
                    return calls;
                }
            }
            fclose(trace);
        }
        nanosleep(&poll_delay, NULL);
    } while (monotonic_seconds() < deadline);
    return 0;
}

static void* run_target(void* unused)
{
    (void)unused;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        abort();
    const time_t deadline = now.tv_sec + 8;
    do {
        for (unsigned i = 0; i < 1024; ++i)
            peak_fork_controller_target();
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            abort();
    } while (now.tv_sec < deadline);
    return NULL;
}

static int child_work(void)
{
    pthread_t threads[3];
    /* Exercise the first child call before starting any application threads. */
    peak_fork_controller_target();
    for (unsigned i = 0; i < 3; ++i)
        if (pthread_create(&threads[i], NULL, run_target, NULL) != 0)
            abort();
    run_target(NULL);
    for (unsigned i = 0; i < 3; ++i)
        if (pthread_join(threads[i], NULL) != 0)
            abort();
    return 0;
}

int main(int argc, char** argv)
{
    unsigned parent_calls = 1;
    if (argc == 2 && strcmp(argv[1], "detached") == 0) {
        parent_calls = wait_for_parent_detach();
        if (parent_calls == 0) {
            fputs("parent did not physically detach before fork\n", stderr);
            return 1;
        }
    } else {
        peak_fork_controller_target();
    }

    const double fork_start = monotonic_seconds();
    pid_t child = fork();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (child == 0)
        return child_work();
    const double fork_end = monotonic_seconds();

    int status;
    pid_t reaped;
    do {
        reaped = waitpid(child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    if (reaped != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "fork controller child failed, waitpid=%ld status=%#x\n",
                (long)reaped, reaped == child ? status : 0);
        return 1;
    }
    printf("%ld %.9f %.9f %u\n", (long)child, fork_start, fork_end, parent_calls);
    return 0;
}
