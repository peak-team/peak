#include <cerrno>
#include <csetjmp>

extern "C" __attribute__((noinline, visibility("default"))) int
attach_collected_throw(int depth, int* destroyed, bool fail, std::jmp_buf* jump);

static int (*volatile recurse)(int, int*, bool, std::jmp_buf*) = attach_collected_throw;

int attach_collected_throw(int depth, int* destroyed, bool fail, std::jmp_buf* jump)
{
    __asm__ volatile(".rept 24; nop; .endr");

    // A longjmp across a live C++ object with a destructor is undefined.
    if (jump != nullptr) {
        if (depth != 0)
            return recurse(depth - 1, destroyed, fail, jump) + 1;
        std::longjmp(*jump, 1);
    }

    struct Cleanup {
        int* count;
        ~Cleanup() { ++*count; }
    } cleanup{destroyed};

    if (depth != 0)
        return recurse(depth - 1, destroyed, fail, nullptr) + 1;
    if (fail) {
        errno = EDOM;
        throw 42;
    }
    return 0;
}
