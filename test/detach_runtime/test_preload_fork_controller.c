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

typedef struct {
    pid_t child;
    double fork_start;
    double fork_end;
    int success;
} ForkResult;

static void* run_fork(void* data)
{
    ForkResult* result = data;
    result->fork_start = monotonic_seconds();
    result->child = fork();
    if (result->child < 0) {
        perror("fork");
        return NULL;
    }
    if (result->child == 0)
        exit(child_work());
    result->fork_end = monotonic_seconds();

    int status;
    pid_t reaped;
    do {
        reaped = waitpid(result->child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    result->success = reaped == result->child && WIFEXITED(status) &&
                      WEXITSTATUS(status) == 0;
    if (!result->success)
        fprintf(stderr, "fork controller child failed, waitpid=%ld status=%#x\n",
                (long)reaped, reaped == result->child ? status : 0);
    return NULL;
}

int main(int argc, char** argv)
{
    unsigned parent_calls = 1;
    int detached = argc == 2 && strcmp(argv[1], "detached") == 0;
    if (detached) {
        parent_calls = wait_for_parent_detach();
        if (parent_calls == 0) {
            fputs("parent did not physically detach before fork\n", stderr);
            return 1;
        }
    } else {
        peak_fork_controller_target();
    }

    ForkResult result = {0};
    if (detached) {
        pthread_attr_t attr;
        pthread_t worker;
        int error = pthread_attr_init(&attr);
        if (error != 0) {
            fprintf(stderr, "pthread_attr_init: %s\n", strerror(error));
            return 1;
        }
        error = pthread_attr_setstacksize(&attr, 64 * 1024);
        if (error != 0) {
            fprintf(stderr, "pthread_attr_setstacksize: %s\n", strerror(error));
            pthread_attr_destroy(&attr);
            return 1;
        }
        int created = pthread_create(&worker, &attr, run_fork, &result);
        pthread_attr_destroy(&attr);
        if (created != 0) {
            fprintf(stderr, "pthread_create: %s\n", strerror(created));
            return 1;
        }
        error = pthread_join(worker, NULL);
        if (error != 0) {
            fprintf(stderr, "pthread_join: %s\n", strerror(error));
            return 1;
        }
    } else {
        run_fork(&result);
    }
    if (!result.success)
        return 1;
    printf("%ld %.9f %.9f %u\n", (long)result.child,
           result.fork_start, result.fork_end, parent_calls);
    return 0;
}
