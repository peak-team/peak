#include <cstdlib>
namespace selector_test {
void *target(unsigned long);
}

__attribute__((constructor)) static void
allocate_with_loader_lock()
{
    void* pointer = selector_test::target(13393);
    if (!pointer || *static_cast<char*>(pointer) != 19) std::abort();
    std::free(pointer);
}
