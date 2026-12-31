#ifdef PEAK_FORK_MODULE_GATE_DSO

extern void fork_in_constructor(void);

__attribute__((constructor)) static void
run_constructor(void)
{
    fork_in_constructor();
}

#else

#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static void (*begin_mutation)(void);
static void (*end_mutation)(void);
static int (*request_detach)(size_t);
static atomic_bool gate_held;
static pthread_t lookup_worker;

__attribute__((noinline, visibility("default"))) void
peak_fork_module_gate_target(void)
{
    __asm__ volatile(".rept 16\n\tnop\n\t.endr" ::: "memory");
}

static void*
hold_gate_during_module_lookup(void* unused)
{
    (void)unused;
    begin_mutation();
    atomic_store(&gate_held, 1);

    /* The constructor holds the loader lock until it finishes. This
     * reproduces the lock ordering of Gum's deferred module sync. */
    void* module = dlopen("libm.so.6", RTLD_NOW | RTLD_LOCAL);
    end_mutation();
    if (module == NULL || dlclose(module) != 0)
        abort();
    return NULL;
}

__attribute__((visibility("default"))) void
fork_in_constructor(void)
{
    if (pthread_create(&lookup_worker, NULL, hold_gate_during_module_lookup, NULL) != 0)
        abort();
    while (!atomic_load(&gate_held))
        sched_yield();

    /* Crossing PEAK_DETACH_COUNT wakes the controller. It must leave the
     * request pending while we hold the loader lock and call fork. */
    for (unsigned i = 0; i < 1024; ++i)
        peak_fork_module_gate_target();
    /* For the expiry case, publish synchronously so the pending age starts
     * before this delay, regardless of when the controller is scheduled. */
    if (request_detach != NULL && !request_detach(0))
        abort();
    usleep(300000);

    pid_t child = fork();
    if (child == 0) {
        peak_fork_module_gate_target();
        exit(0);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        abort();

}

int
main(int argc, char** argv)
{
    begin_mutation = dlsym(RTLD_DEFAULT, "gum_interceptor_peak_begin_module_mutation");
    end_mutation = dlsym(RTLD_DEFAULT, "gum_interceptor_peak_end_module_mutation");
    if ((argc != 2 && argc != 3) || begin_mutation == NULL || end_mutation == NULL)
        return 1;
    if (argc == 3) {
        request_detach = dlsym(RTLD_DEFAULT, "peak_general_listener_request_detach");
        if (request_detach == NULL)
            return 1;
    }
    void* module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (module == NULL || pthread_join(lookup_worker, NULL) != 0)
        return 1;
    /* Ordinary process finalization also drains the pending detach. */
    return dlclose(module) != 0;
}

#endif
