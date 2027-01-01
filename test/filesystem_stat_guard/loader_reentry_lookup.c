#define _GNU_SOURCE
#include <stdatomic.h>
#include <string.h>

extern _Atomic int loader_reentry_lookup_started;
extern _Thread_local int loader_reentry_worker;
extern void *__real_dlsym(void *scope, const char *name);

void *__wrap_dlsym(void *scope, const char *name)
{
    if (loader_reentry_worker && strcmp(name, "statfs") == 0)
        atomic_store(&loader_reentry_lookup_started, 1);
    return __real_dlsym(scope, name);
}
