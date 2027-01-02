#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <thread>

int main(int argc, char** argv)
{
    if (argc != 2) return 1;
    auto* handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) return 2;
    auto target = reinterpret_cast<void* (*)(unsigned long)>(
        dlsym(handle, "_ZN13selector_test6targetEm"));
    if (target == nullptr) return 3;

    using namespace std::chrono;
    for (unsigned call = 0; call < 1000; ++call) {
        auto* value = static_cast<unsigned char*>(target(17317));
        if (value == nullptr || *value != 19) return 4;
        std::free(value);
        std::this_thread::sleep_for(milliseconds(2));
    }
}
