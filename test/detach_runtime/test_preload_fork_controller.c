#define _GNU_SOURCE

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

static void check_pthread(int error, const char* operation)
{
    if (error != 0) {
        fprintf(stderr, "%s: %s\n", operation, strerror(error));
        exit(1);
    }
}

typedef struct {
    pid_t child;
    double fork_start;
    double fork_end;
    int success;
    const pthread_attr_t* saved_defaults;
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
    if (result->child == 0) {
        /* Restore application defaults after PEAK has started its helpers. */
        if (result->saved_defaults)
            check_pthread(pthread_setattr_default_np(result->saved_defaults),
                          "restore child defaults");
        exit(child_work());
    }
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
        /* Exercise both the caller stack and process-wide helper defaults. */
        pthread_attr_t attr, saved;
        pthread_t worker;
        check_pthread(pthread_getattr_default_np(&saved), "save defaults");
        check_pthread(pthread_attr_init(&attr), "pthread_attr_init");
        size_t stack_size = 64 * 1024;
        long minimum_stack_size = sysconf(_SC_THREAD_STACK_MIN);
        if (minimum_stack_size > 0 && (size_t)minimum_stack_size > stack_size)
            stack_size = (size_t)minimum_stack_size;
        check_pthread(pthread_attr_setstacksize(&attr, stack_size), "set small stack");
        check_pthread(pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED),
                      "set detached");
        check_pthread(pthread_setattr_default_np(&attr), "set process defaults");
        check_pthread(pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE),
                      "set joinable");
        result.saved_defaults = &saved;
        int error = pthread_create(&worker, &attr, run_fork, &result);
        if (!error)
            error = pthread_join(worker, NULL);
        check_pthread(pthread_setattr_default_np(&saved), "restore parent defaults");
        pthread_attr_destroy(&attr);
        pthread_attr_destroy(&saved);
        if (error) {
            fprintf(stderr, "small-stack fork worker: %s\n", strerror(error));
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
