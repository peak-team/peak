#include <cstdlib>
#include <dlfcn.h>
int main(int argc, char **argv)
{
    if (argc != 4) return 1;
    auto bind = [](const char *path) {
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        return h == nullptr ? nullptr :
            reinterpret_cast<void *(*)(unsigned long)>(
                dlsym(h, "_ZN13selector_test6targetEm"));
    };
    auto selected = bind(argv[1]);
    auto foreign = bind(argv[2]);
    if (!selected || !foreign) return 2;
    if (!dlopen(argv[3], RTLD_NOW | RTLD_LOCAL)) return 4;
    for (unsigned i = 0; i != 6; ++i) {
        void *a = selected(11191);
        void *b = foreign(12292);
        if (!a || !b || *static_cast<char *>(a) != 19 ||
            *static_cast<char *>(b) != 19) return 3;
        std::free(a);
        std::free(b);
    }
}
