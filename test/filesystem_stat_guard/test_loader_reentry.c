#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/vfs.h>

_Atomic int loader_reentry_lookup_started;
_Thread_local int loader_reentry_worker;
static pthread_t worker;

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
