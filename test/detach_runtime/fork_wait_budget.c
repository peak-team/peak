#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

__attribute__((noinline, used, visibility("default")))
uint64_t fork_wait_budget_target(uint64_t value)
{
    __asm__ volatile(".rept 16\n\tnop\n\t.endr" : "+r"(value));
    return value + 1;
}

static double now(void)
{
    struct timespec timestamp;
    if (clock_gettime(CLOCK_MONOTONIC, &timestamp) != 0)
        abort();
    return timestamp.tv_sec + timestamp.tv_nsec * 1e-9;
}

static void work(uint64_t calls)
{
    uint64_t value = 0;
    for (uint64_t i = 0; i < calls; ++i)
        value = fork_wait_budget_target(value);
    if (value != calls)
        abort();
}

static void join(pid_t child)
{
    pid_t finished;
    int status;
    do {
        finished = waitpid(child, &status, 0);
    } while (finished < 0 && errno == EINTR);
    if (finished != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        abort();
}

static void report(pid_t parent, unsigned depth, uint64_t calls,
                   double started, double finished_work, double finished_wait)
{
    char line[256];
    int length = snprintf(line, sizeof(line),
                          "%ld %ld %u %" PRIu64 " %.9f %.9f %.9f\n",
                          (long)getpid(), (long)parent, depth, calls,
                          started, finished_work, finished_wait);
    if (length < 0 || (size_t)length >= sizeof(line) ||
        write(STDOUT_FILENO, line, (size_t)length) != length)
        abort();
}

static void run_child(pid_t parent, unsigned depth, uint64_t calls,
                      unsigned descendants, unsigned idle_ms)
{
    double started = now();
    work(calls);
    double finished_work = now();
    struct timespec remaining = { .tv_sec = idle_ms / 1000,
                                  .tv_nsec = (long)(idle_ms % 1000) * 1000000L };
    while (idle_ms && nanosleep(&remaining, &remaining) != 0) {
        if (errno != EINTR)
            abort();
    }
    if (descendants > 0) {
        pid_t current = getpid();
        pid_t child = fork();
        if (child < 0)
            abort();
        if (child == 0)
            run_child(current, depth + 1, calls, descendants - 1, idle_ms);
        join(child);
    }
    report(parent, depth, calls, started, finished_work, now());
    exit(0);
}

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 6)
        return 2;

    uint64_t parent_calls = strtoull(argv[2], NULL, 10);
    uint64_t child_calls = strtoull(argv[3], NULL, 10);
    unsigned child_count = (unsigned)strtoul(argv[4], NULL, 10);
    unsigned idle_ms = argc == 6 ? (unsigned)strtoul(argv[5], NULL, 10) : 0;
    int serial = strcmp(argv[1], "serial") == 0;
    int parallel = strcmp(argv[1], "parallel") == 0;
    int nested = strcmp(argv[1], "nested") == 0;
    if ((!serial && !parallel && !nested) ||
        child_count == 0 || child_count > 64 || child_calls == 0)
        return 2;

    double started = now();
    work(parent_calls);
    double finished_work = now();
    pid_t parent = getpid();
    pid_t children[64];
    unsigned direct = nested ? 1 : child_count;
    for (unsigned i = 0; i < direct; ++i) {
        pid_t child = fork();
        if (child < 0)
            abort();
        if (child == 0)
            run_child(parent, 1, child_calls, nested ? child_count - 1 : 0, idle_ms);
        if (serial)
            join(child);
        else
            children[i] = child;
    }
    if (!serial) {
        for (unsigned i = 0; i < direct; ++i)
            join(children[i]);
    }
    report(0, 0, parent_calls, started, finished_work, now());
    return 0;
}
