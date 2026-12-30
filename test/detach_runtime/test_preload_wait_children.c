#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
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

static int wait_for(pid_t child, int code)
{
    int status = 0;
    pid_t reaped;
    do {
        reaped = waitpid(child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    if (reaped != child || !WIFEXITED(status) || WEXITSTATUS(status) != code) {
        if (reaped < 0) {
            fprintf(stderr, "waitpid(%ld) failed: %s\n",
                    (long)child, strerror(errno));
        } else if (WIFSIGNALED(status)) {
            fprintf(stderr, "process %ld terminated by signal %d (expected exit %d)\n",
                    (long)reaped, WTERMSIG(status), code);
        } else {
            fprintf(stderr, "process %ld: wait status %#x (expected exit %d)\n",
                    (long)reaped, status, code);
        }
        return 0;
    }
    return 1;
}

static double monotonic_seconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        _exit(1);
    }
    return now.tv_sec + now.tv_nsec * 1e-9;
}

static void child_cleanup(void)
{
    (void)peak_preload_wait_target(0);
}

enum { PARALLEL_WORKERS = 16, CALLS_PER_WORKER = 20000 };

typedef struct {
    pthread_barrier_t* start;
    int result;
} ParallelWorker;

static void* parallel_work(void* data)
{
    ParallelWorker* worker = data;
    int barrier = pthread_barrier_wait(worker->start);
    if (barrier != 0 && barrier != PTHREAD_BARRIER_SERIAL_THREAD)
        abort();

    for (int i = 0; i < CALLS_PER_WORKER; i++) {
        worker->result = peak_preload_wait_target(worker->result);
    }
    return NULL;
}

static unsigned long parallel_child_calls(void)
{
    pthread_barrier_t start;
    pthread_t threads[PARALLEL_WORKERS];
    ParallelWorker workers[PARALLEL_WORKERS];

    if (pthread_barrier_init(&start, NULL, PARALLEL_WORKERS) != 0)
        abort();
    for (int i = 0; i < PARALLEL_WORKERS; i++) {
        workers[i] = (ParallelWorker){ .start = &start, .result = 0 };
        if (pthread_create(&threads[i], NULL, parallel_work, &workers[i]) != 0)
            abort();
    }
    for (int i = 0; i < PARALLEL_WORKERS; i++) {
        if (pthread_join(threads[i], NULL) != 0 ||
            workers[i].result != CALLS_PER_WORKER)
            abort();
    }
    if (pthread_barrier_destroy(&start) != 0)
        abort();
    return (unsigned long)PARALLEL_WORKERS * CALLS_PER_WORKER;
}

static int child_work(int warm, int parallel)
{
    if (atexit(child_cleanup) != 0)
        return 1;
    unsigned long worker_calls = parallel ? parallel_child_calls() : 0;
    unsigned long calls = 0;
    int result = 0;
    double end = monotonic_seconds() + (warm ? 0.15 : 0);
    do {
        for (int i = 0; i < 256; i++) {
            result = peak_preload_wait_target(result);
        }
        calls += 256;
    } while (monotonic_seconds() < end);
    if ((unsigned long)result != calls) {
        return 1;
    }
    printf("child_calls %lu\n", worker_calls + calls);
    fflush(stdout);

    pid_t grandchild = peak_preload_fork_target();
    if (grandchild < 0) {
        return 1;
    }
    if (grandchild == 0) {
        exit(peak_preload_wait_target(41));
    }
    printf("grandchild_pid %ld\n", (long)grandchild);
    return wait_for(grandchild, 42) ? 42 : 1;
}

static atomic_uint churn_completed;
static atomic_int churn_stop;

static void* churn_leaf(void* profile)
{
    (void)profile;
    if (peak_preload_wait_target(41) != 42)
        abort();
    return NULL;
}

static void* churn_create(void* profile)
{
    do {
        pthread_t thread;
        if (pthread_create(&thread, NULL, churn_leaf, profile) != 0 ||
            pthread_join(thread, NULL) != 0)
            abort();
        if (profile != NULL)
            return NULL;
        atomic_fetch_add_explicit(&churn_completed, 1, memory_order_relaxed);
    } while (!atomic_load_explicit(&churn_stop, memory_order_relaxed));
    return NULL;
}

static int churn_case(void)
{
    enum { CHURN_THREADS = 12, CHURN_FORKS = 8 };
    pthread_t churners[CHURN_THREADS];
    if (peak_preload_wait_target(41) != 42)
        return 1;
    for (size_t i = 0; i < CHURN_THREADS; i++)
        if (pthread_create(&churners[i], NULL, churn_create, NULL) != 0)
            abort();
    while (atomic_load_explicit(&churn_completed, memory_order_relaxed) < CHURN_THREADS)
        sched_yield();

    for (size_t i = 0; i < CHURN_FORKS; i++) {
        /* The parent is still creating and joining threads. Exercise a
         * fresh Gum hook and nested pthread_create after each fork. */
        pid_t child = fork();
        if (child < 0)
            abort();
        if (child == 0) {
            pthread_t thread;
            int profile = 1;
            if (pthread_create(&thread, NULL, churn_create, &profile) != 0 ||
                pthread_join(thread, NULL) != 0)
                abort();
            exit(peak_preload_wait_target(41));
        }
        printf("churn_child_pid %ld\n", (long)child);
        fflush(stdout);
        if (!wait_for(child, 42))
            abort();
    }

    atomic_store_explicit(&churn_stop, 1, memory_order_relaxed);
    for (size_t i = 0; i < CHURN_THREADS; i++)
        if (pthread_join(churners[i], NULL) != 0)
            abort();
    printf("churn_completed %u\n", atomic_load(&churn_completed));
    return peak_preload_wait_target(42) == 43 ? 0 : 1;
}

static int earlier_prepare_enabled;
static int earlier_prepare_called;

static void earlier_prepare(void)
{
    if (!earlier_prepare_enabled)
        return;

    pthread_t thread;
    int profile = 1;
    if (peak_preload_wait_target(41) != 42 ||
        pthread_create(&thread, NULL, churn_leaf, &profile) != 0 ||
        pthread_join(thread, NULL) != 0)
        abort();
    earlier_prepare_called = 1;
}

static void earlier_child(void)
{
    if (earlier_prepare_enabled && peak_preload_wait_target(41) != 42)
        _exit(1);
}

static void register_earlier_prepare(void)
{
    if (pthread_atfork(earlier_prepare, NULL, earlier_child) != 0)
        abort();
}

/* Main executable preinit runs before the preload library's constructors.
 * Its prepare callback runs before PEAK acquires Gum locks. */
__attribute__((used, section(".preinit_array")))
static void (*const earlier_prepare_registration)(void) = register_earlier_prepare;

static void* fork_with_earlier_prepare(void* unused)
{
    (void)unused;
    /* Applications can repurpose a descriptor left open by a library.
     * Replacing an inherited task directory must not lose the pipe. */
    int fds[2];
    struct stat tasks;
    if (pipe(fds) != 0 || stat("/proc/self/task", &tasks) != 0)
        abort();
    for (int fd = 3; fd < 64; ++fd) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_dev == tasks.st_dev && st.st_ino == tasks.st_ino) {
            if (dup2(fds[1], fd) < 0)
                abort();
            close(fds[1]);
            fds[1] = fd;
            break;
        }
    }
    pid_t child = fork();
    if (child < 0)
        abort();
    if (child == 0) {
        if (write(fds[1], "x", 1) != 1)
            _exit(2);
        _exit(earlier_prepare_called ? peak_preload_wait_target(41) : 1);
    }
    close(fds[1]);
    char byte;
    if (read(fds[0], &byte, 1) != 1 || byte != 'x')
        abort();
    close(fds[0]);
    printf("earlier_child_pid %ld\n", (long)child);
    fflush(stdout);
    if (!wait_for(child, 42))
        abort();
    return NULL;
}

static int earlier_prepare_case(void)
{
    pthread_t thread;
    if (peak_preload_wait_target(41) != 42)
        return 1;
    earlier_prepare_enabled = 1;
    if (pthread_create(&thread, NULL, fork_with_earlier_prepare, NULL) != 0 ||
        pthread_join(thread, NULL) != 0)
        abort();
    return peak_preload_wait_target(42) == 43 ? 0 : 1;
}

typedef struct {
    pid_t child;
    bool wait_in_child_thread;
} ForkThreadArgs;

static void* delayed_child_target(void* unused)
{
    (void)unused;
    const struct timespec delay = { .tv_nsec = 10000000L };
    (void)nanosleep(&delay, NULL);
    if (peak_preload_wait_target(40) != 41)
        abort();
    return NULL;
}

static atomic_bool live_worker_ready;
static atomic_bool live_worker_can_return;

static void wait_for_live_worker_release(void)
{
    atomic_store_explicit(&live_worker_ready, true, memory_order_release);
    while (!atomic_load_explicit(&live_worker_can_return, memory_order_acquire))
        sched_yield();
}

__attribute__((noinline, visibility("default")))
void peak_preload_exit_worker_target(long duration_ns)
{
    if (duration_ns == 0) {
        wait_for_live_worker_release();
        return;
    }
    struct timespec duration = { .tv_nsec = duration_ns };
    while (nanosleep(&duration, &duration) == -1 && errno == EINTR)
        continue;
}

/* The fork caller is the only application thread in the child. In one mode
 * it returns from the start routine. In the other it exits while a peer
 * continues and records a delayed final call. */
static void* fork_from_worker(void* data)
{
    ForkThreadArgs* args = data;
    pid_t child = fork();
    if (child < 0)
        abort();
    if (child == 0) {
        if (peak_preload_wait_target(40) != 41 ||
            peak_preload_wait_target(41) != 42)
            _exit(2);
        if (args->wait_in_child_thread) {
            pthread_t peer;
            /* Only the fork caller records this target. Its timing must
             * survive pthread_exit even though the remaining peer never joins it. */
            peak_preload_exit_worker_target(1000000L);
            if (pthread_create(&peer, NULL, delayed_child_target, NULL) != 0)
                _exit(3);
            pthread_exit(NULL);
        }
        return NULL;
    }
    args->child = child;
    return NULL;
}

static int fork_worker_exit_case(bool wait_in_child_thread)
{
    if (peak_preload_wait_target(39) != 40)
        return 1;

    ForkThreadArgs args = { .child = -1, .wait_in_child_thread = wait_in_child_thread };
    pthread_t worker;
    if (pthread_create(&worker, NULL, fork_from_worker, &args) != 0 ||
        pthread_join(worker, NULL) != 0 || args.child < 0)
        abort();

    printf("thread_child_pid %ld\n", (long)args.child);
    fflush(stdout);
    return wait_for(args.child, 0) ? 0 : 1;
}

static pthread_key_t destructor_fork_key;
static unsigned int destructor_fork_round;
static unsigned int destructor_round;
static pid_t destructor_child = -1;
static pthread_t early_destructor_worker;
static pthread_mutex_t early_destructor_gate = PTHREAD_MUTEX_INITIALIZER;

static void fork_from_key_destructor(void* data)
{
    if (++destructor_round == destructor_fork_round) {
        destructor_child = fork();
        if (destructor_child < 0)
            abort();
    }
    if (destructor_child == 0 && peak_preload_wait_target(40) != 41)
        _exit(2);
    if (destructor_round < 4 && pthread_setspecific(destructor_fork_key, data) != 0)
        abort();
}

static void* set_destructor_fork_key(void* unused)
{
    (void)unused;
    if (pthread_setspecific(destructor_fork_key, &destructor_fork_key) != 0)
        abort();
    return NULL;
}

static void* set_early_destructor_fork_key(void* data)
{
    if (pthread_mutex_lock(&early_destructor_gate) != 0 ||
        pthread_mutex_unlock(&early_destructor_gate) != 0)
        abort();
    return set_destructor_fork_key(data);
}

/* Create the worker before the preloaded library installs pthread hooks.
 * The main thread lets it proceed once the profiler is ready. */
static void start_early_destructor_worker(int argc, char** argv)
{
    if (argc != 2 || (strcmp(argv[1], "early-destructor-second") != 0 &&
                      strcmp(argv[1], "early-destructor-final") != 0))
        return;
    if (pthread_mutex_lock(&early_destructor_gate) != 0 ||
        pthread_create(&early_destructor_worker, NULL, set_early_destructor_fork_key,
                       NULL) != 0)
        abort();
}

__attribute__((used, section(".preinit_array")))
static void (*const early_destructor_registration)(int, char**) = start_early_destructor_worker;

static int fork_key_destructor_case(unsigned int round, bool early)
{
    if (peak_preload_wait_target(39) != 40)
        return 1;
    destructor_fork_round = round;
    pthread_t worker = early_destructor_worker;
    if (pthread_key_create(&destructor_fork_key, fork_from_key_destructor) != 0)
        abort();
    int error = early ? pthread_mutex_unlock(&early_destructor_gate) :
                        pthread_create(&worker, NULL, set_destructor_fork_key, NULL);
    if (error != 0)
        abort();
    if (pthread_join(worker, NULL) != 0 || destructor_child < 0)
        abort();
    printf("thread_child_pid %ld\n", (long)destructor_child);
    fflush(stdout);
    return wait_for(destructor_child, 0) ? 0 : 1;
}

static atomic_bool stall_child_report;

/* Block the report writer on a stdio lock held by the interrupted caller. */
__attribute__((visibility("default")))
int renameat(int olddirfd, const char* oldpath, int newdirfd, const char* newpath)
{
    if (atomic_load_explicit(&stall_child_report, memory_order_relaxed)) {
        static const char marker[] = "report_writer_reached_stdio_lock\n";
        (void)write(STDOUT_FILENO, marker, sizeof(marker) - 1);
        flockfile(stdout);
        funlockfile(stdout);
    }
    return (int)syscall(SYS_renameat, olddirfd, oldpath, newdirfd, newpath);
}

static void immediate_exit_signal_handler(int signal_number)
{
    (void)signal_number;
    _exit(42);
}

static void* retired_exit_worker(void* unused)
{
    (void)unused;
    peak_preload_exit_worker_target(20000000L);
    return NULL;
}

static void* live_exit_worker(void* in_flight)
{
    peak_preload_exit_worker_target(10000000L);
    peak_preload_exit_worker_target(30000000L);
    if (*(const bool*)in_flight)
        peak_preload_exit_worker_target(0);
    else
        wait_for_live_worker_release();
    return NULL;
}

int main(int argc, char** argv)
{
    if (argc == 2 && strcmp(argv[1], "thread-return") == 0)
        return fork_worker_exit_case(false);
    if (argc == 2 && strcmp(argv[1], "thread-pthread-exit") == 0)
        return fork_worker_exit_case(true);
    if (argc == 2 && strcmp(argv[1], "thread-destructor-second") == 0)
        return fork_key_destructor_case(2, false);
    if (argc == 2 && strcmp(argv[1], "thread-destructor-final") == 0)
        return fork_key_destructor_case(4, false);
    if (argc == 2 && strcmp(argv[1], "early-destructor-second") == 0)
        return fork_key_destructor_case(2, true);
    if (argc == 2 && strcmp(argv[1], "early-destructor-final") == 0)
        return fork_key_destructor_case(4, true);
    if (argc == 2 && strcmp(argv[1], "churn") == 0)
        return churn_case();
    if (argc == 2 && strcmp(argv[1], "earlier-prepare") == 0)
        return earlier_prepare_case();

    int stalled_report = argc == 2 && strcmp(argv[1], "signal-exit-stalled-report") == 0;
    bool racing_exit = argc == 2 && strcmp(argv[1], "live-worker-returning") == 0;
    bool in_flight = racing_exit || (argc == 2 && strcmp(argv[1], "live-worker-in-flight") == 0);
    bool live_exit = in_flight || (argc == 2 && strcmp(argv[1], "live-worker-exit") == 0);
    int signal_exit = live_exit || stalled_report || (argc == 2 && strcmp(argv[1], "signal-exit") == 0);
    int raw_exit = signal_exit || (argc == 2 && strcmp(argv[1], "raw-exit") == 0);
    int parallel_warm = argc == 2 && strcmp(argv[1], "parallel-warm") == 0;
    int warm = parallel_warm || (argc == 2 && strcmp(argv[1], "warm") == 0);
    int parallel = parallel_warm ||
        (argc == 2 && strcmp(argv[1], "parallel-count") == 0);
    if (!parallel && peak_preload_wait_target(41) != 42)
        return 1;
    /* Fork before an exec/wait round trip can hide races with startup
     * workers. Exercise pthread_create from a cold child as well as a
     * return through an inherited profiled frame. */
    pid_t child = parallel ? fork() : peak_preload_fork_target();
    if (child < 0) {
        perror("fork");
        return 1;
    }
    if (child == 0) {
        if (parallel && peak_preload_wait_target(41) != 42)
            _exit(1);
        if (signal_exit) {
            struct sigaction action = { .sa_handler = immediate_exit_signal_handler };
            if (sigemptyset(&action.sa_mask) != 0 ||
                sigaction(SIGUSR1, &action, NULL) != 0 ||
                peak_preload_wait_target(41) != 42)
                _exit(1);
            if (live_exit) {
                pthread_t worker;
                if (pthread_create(&worker, NULL, retired_exit_worker, NULL) != 0 ||
                    pthread_join(worker, NULL) != 0 ||
                    pthread_create(&worker, NULL, live_exit_worker, &in_flight) != 0)
                    _exit(1);
                peak_preload_exit_worker_target(20000000L);
                while (!atomic_load_explicit(&live_worker_ready, memory_order_acquire))
                    sched_yield();
                if (!in_flight)
                    exit(42);
                if (racing_exit)
                    atomic_store_explicit(&live_worker_can_return, true, memory_order_release);
            }
            if (stalled_report) {
                atomic_store_explicit(&stall_child_report, true, memory_order_relaxed);
                flockfile(stdout);
            }
            raise(SIGUSR1);
            _exit(1);
        }
        if (raw_exit)
            _exit(peak_preload_wait_target(41));
        return child_work(warm, parallel);
    }
    printf("child_pid %ld\n", (long)child);
    if (!wait_for(child, 42)) {
        return 1;
    }

    if (parallel && peak_preload_wait_target(41) != 42) {
        return 1;
    }

    pid_t exec_child = fork();
    if (exec_child < 0) {
        return 1;
    }
    if (exec_child == 0) {
        char* const args[] = { "/bin/true", NULL };
        char* const env[] = { NULL };
        execve(args[0], args, env);
        _exit(1);
    }
    if (!wait_for(exec_child, 0)) {
        return 1;
    }

    if (raw_exit) {
        pid_t second_child = peak_preload_fork_target();
        if (second_child < 0) {
            return 1;
        }
        if (second_child == 0) {
            _Exit(peak_preload_wait_target(41));
        }
        printf("second_child_pid %ld\n", (long)second_child);
        if (!wait_for(second_child, 42)) {
            return 1;
        }
    }

    int status;
    pid_t reaped = waitpid(-1, &status, WNOHANG);
    if (reaped != -1 || errno != ECHILD) {
        fprintf(stderr, "expected ECHILD after reaping the application child, got %ld (errno %d)\n",
                (long)reaped, errno);
        return 1;
    }

    return peak_preload_wait_target(42) == 43 ? 0 : 1;
}
