#include <assert.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/vfs.h>

extern _Atomic int loader_reentry_lookup_started;
extern void loader_reentry_start_worker(void);

__attribute__((constructor))
static void query_in_constructor(void)
{
    /* The constructor holds the loader lock. Make the peer reach its lookup
     * before we also query, so pthread_once must remain available here. */
    loader_reentry_start_worker();
    while (!atomic_load(&loader_reentry_lookup_started))
        sched_yield();
    struct statfs value;
    assert(statfs(".", &value) == 0);
}
