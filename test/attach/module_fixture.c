#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <sys/prctl.h>

typedef int (*PluginTarget)(int);

int main(int argc, char **argv)
{
    if (argc != 3 || prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0) != 0)
        return 2;
    void *first = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    void *second = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    if (first == NULL || second == NULL || first == second)
        return 3;
    PluginTarget initial = (PluginTarget)dlsym(first, "peak_attach_plugin_target");
    PluginTarget extra = (PluginTarget)dlsym(first, "peak_attach_plugin_extra");
    PluginTarget other = (PluginTarget)dlsym(second, "peak_attach_plugin_target");
    PluginTarget last = (PluginTarget)dlsym(first, "peak_attach_plugin_last");
    if (initial == NULL || extra == NULL || other == NULL || last == NULL ||
        initial == other)
        return 4;
    puts("ready");
    fflush(stdout);
    if (getchar() != 'Q' || dlclose(second) != 0 || dlclose(first) != 0)
        return 5;
    /* Releasing both application references must leave both patched
     * images mapped even when their startup requests were interleaved. */
    first = dlopen(argv[1], RTLD_NOW | RTLD_NOLOAD);
    second = dlopen(argv[2], RTLD_NOW | RTLD_NOLOAD);
    if (first == NULL || second == NULL ||
        dlclose(second) != 0 || dlclose(first) != 0)
        return 6;
    for (int i = 0; i < 10; ++i) {
        if (initial(i) != i + 1 || extra(i) != i + 2 ||
            other(i) != i + 1 || last(i) != i + 3)
            return 7;
    }
    return 0;
}
