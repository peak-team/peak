#include <cstdlib>
#include <dlfcn.h>
int main(int argc, char **argv)
{
    if (argc != 4) return 1;
    auto bind = [](const char *path, const char *symbol) {
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        return h == nullptr ? nullptr :
            reinterpret_cast<void *(*)(unsigned long)>(
                dlsym(h, symbol));
    };
    auto selected = bind(argv[1], "_ZN13selector_test6targetEm");
    auto foreign = bind(argv[2], "_ZN13selector_test6targetEm");
    auto legacy = bind(argv[1], "legacy_target");
    if (!selected || !foreign || !legacy) return 2;
    if (!dlopen(argv[3], RTLD_NOW | RTLD_LOCAL)) return 4;
    for (unsigned i = 0; i != 6; ++i) {
        void *a = selected(11191);
        void *b = foreign(12292);
        void *c = legacy(14494);
        if (!a || !b || !c || *static_cast<char *>(a) != 19 ||
            *static_cast<char *>(b) != 19 ||
            *static_cast<char *>(c) != 19) return 3;
        std::free(a);
        std::free(b);
        std::free(c);
    }
}
