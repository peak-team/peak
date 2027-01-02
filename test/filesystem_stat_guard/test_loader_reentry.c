#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/vfs.h>

_Atomic int loader_reentry_lookup_started;
_Thread_local int loader_reentry_worker;
static pthread_t worker;
static _Atomic int signal_delivered;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal acknowledgment must be lock-free");

static void acknowledge_signal(int signo)
{
    (void)signo;
    atomic_store(&signal_delivered, 1);
}

void loader_reentry_signal_worker(void)
{
    assert(pthread_kill(worker, SIGUSR1) == 0);
    while (!atomic_load(&signal_delivered))
        sched_yield();
}

static void *query(void *unused)
{
    (void)unused;
    loader_reentry_worker = 1;
    struct statfs value;
    assert(statfs(".", &value) == 0);
    return NULL;
}

void loader_reentry_start_worker(void)
{
    assert(pthread_create(&worker, NULL, query, NULL) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    struct sigaction action = {.sa_handler = acknowledge_signal};
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGUSR1, &action, NULL) == 0);
    void *constructor = dlopen(argv[1], RTLD_NOW);
    if (!constructor) {
        fprintf(stderr, "filesystem query constructor: %s\n", dlerror());
        return 1;
    }
    assert(pthread_join(worker, NULL) == 0);
    assert(dlclose(constructor) == 0);
    puts("filesystem-stat constructor and worker both completed");
    return 0;
}
