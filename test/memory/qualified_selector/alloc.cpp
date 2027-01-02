#include <cstdlib>
#include <cstring>
namespace selector_test {
__attribute__((noinline)) void * leaf(unsigned long size)
{
    void *p = std::malloc(size);
    if (p != nullptr) std::memset(p, 19, size);
    return p;
}
__attribute__((noinline)) void * target(unsigned long size)
{
    void *p = leaf(size);
    asm volatile("" : "+r"(p));
    return p;
}
}

#ifndef PEAK_TEST_FOREIGN
extern "C" __attribute__((noinline)) void * legacy_target(unsigned long size)
{
    void *p = selector_test::leaf(size);
    asm volatile("" : "+r"(p));
    return p;
}
#endif

#ifdef PEAK_TEST_OVERLOAD
namespace selector_test {
__attribute__((noinline)) void * target(unsigned int size)
{
    void *p = leaf(size);
    asm volatile("" : "+r"(p));
    return p;
}
}
#endif
