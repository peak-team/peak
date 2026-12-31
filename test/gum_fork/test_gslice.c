#define _GNU_SOURCE
#include "frida-gum.h"

#include <assert.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern guint8 peak_allocator[];
extern GMutex peak_gslice_init_mutex;

typedef struct {
    GMutex *mutex;
    pthread_barrier_t ready;
    sem_t requested;
    gboolean saw_prepare;
} HeldMutex;

static _Thread_local HeldMutex *expected_lock;
extern void __real__frida_g_mutex_lock(GMutex *mutex);

/* The holder waits for the fork prepare callback to request this exact
 * lock. A test-only linker wrap works with both GMutex implementations. */
void
__wrap__frida_g_mutex_lock(GMutex *mutex)
{
    if (expected_lock != NULL && mutex == expected_lock->mutex)
        assert(sem_post(&expected_lock->requested) == 0);
    __real__frida_g_mutex_lock(mutex);
}

static void*
hold_mutex(void *data)
{
    HeldMutex *held = data;
    g_mutex_lock(held->mutex);
    pthread_barrier_wait(&held->ready);
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 5;
    held->saw_prepare = sem_timedwait(&held->requested, &deadline) == 0;
    g_mutex_unlock(held->mutex);
    return NULL;
}

static void*
touch_interceptor(void *data)
{
    GumInterceptor *interceptor = data;
    gum_interceptor_ignore_current_thread(interceptor);
    gum_interceptor_unignore_current_thread(interceptor);
    return NULL;
}

static void
check_fork(GMutex *mutex, GumInterceptor *interceptor)
{
    HeldMutex held = {.mutex = mutex};
    pthread_t peer;
    assert(pthread_barrier_init(&held.ready, NULL, 2) == 0);
    assert(sem_init(&held.requested, 0, 0) == 0);
    assert(pthread_create(&peer, NULL, hold_mutex, &held) == 0);
    pthread_barrier_wait(&held.ready);

    expected_lock = &held;
    pid_t child = fork();
    expected_lock = NULL;
    assert(child >= 0);
    if (child == 0) {
        alarm(5);
        assert(g_mutex_trylock(mutex));
        g_mutex_unlock(mutex);

        /* The second fresh Gum context can collect the first thread's
         * deferred GLib private cleanup. */
        pthread_t worker;
        assert(pthread_create(&worker, NULL, touch_interceptor, interceptor) == 0);
        assert(pthread_join(worker, NULL) == 0);
        assert(pthread_create(&worker, NULL, touch_interceptor, interceptor) == 0);
        assert(pthread_join(worker, NULL) == 0);
        _exit(0);
    }

    int status;
    assert(pthread_join(peer, NULL) == 0);
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(held.saw_prepare);
    assert(g_mutex_trylock(mutex));
    g_mutex_unlock(mutex);
    assert(sem_destroy(&held.requested) == 0);
    assert(pthread_barrier_destroy(&held.ready) == 0);
}

int
main(void)
{
    assert(gum_interceptor_peak_unwind_lifecycle_init());
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    g_slice_set_config(G_SLICE_CONFIG_ALWAYS_MALLOC, TRUE);
    G_GNUC_END_IGNORE_DEPRECATIONS
    gum_init_embedded();

    GumInterceptor *interceptor = gum_interceptor_obtain();
    check_fork(&peak_gslice_init_mutex, interceptor);
    check_fork((GMutex *)(peak_allocator + 0x60), interceptor);

    g_object_unref(interceptor);
    return 0;
}
