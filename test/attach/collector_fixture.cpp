#include <atomic>
#include <cerrno>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <sys/prctl.h>

extern "C" int attach_collected_first(int);
extern "C" int attach_collected_second(int);
extern "C" int attach_collected_throw(int, int*, bool, std::jmp_buf*);

static std::atomic<int> ready{0};
static std::atomic<bool> run{false};
static std::atomic<int> completed{0};

static void worker()
{
    ready.fetch_add(1);
    while (!run.load())
        std::this_thread::yield();

    void *(*volatile allocate)(size_t) = std::malloc;
    void *memory = allocate(256);
    if (!memory)
        std::abort();
    try {
        throw attach_collected_first(5);
    } catch (int value) {
        if (attach_collected_second(value) == 12)
            completed.fetch_add(1);
    }
    std::free(memory);
}

static bool unwinds_through_profiled_calls()
{
    int destroyed = 0;
    bool caught = false;
    try {
        (void)attach_collected_throw(8, &destroyed, true, nullptr);
    } catch (int value) {
        caught = value == 42 && destroyed == 9 && errno == EDOM;
    }
    if (!caught)
        return false;

    std::jmp_buf jump;
    if (setjmp(jump) == 0) {
        (void)attach_collected_throw(8, nullptr, false, &jump);
        return false;
    }
    const int result = attach_collected_throw(8, &destroyed, false, nullptr);
    return result == 8 && destroyed == 18;
}

int main()
{
    if (prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0) != 0)
        return 77;

    std::thread first(worker), second(worker);
    while (ready.load() != 2)
        std::this_thread::yield();
    std::puts("ready");
    std::fflush(stdout);
    int command = std::getchar();
    const bool passed = command == 'E' ? unwinds_through_profiled_calls() : command == 'G';
    run.store(true);
    first.join();
    second.join();
    return passed && completed.load() == 2 ? 0 : 1;
}
