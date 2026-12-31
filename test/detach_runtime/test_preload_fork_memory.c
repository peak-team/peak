#include <errno.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PARENT_SIZE = 41017, CHILD_SIZE = 53021, ALLOCATIONS = 16 };

__attribute__((noinline, used, visibility("default"))) void
peak_fork_memory_target(unsigned int value)
{
    __asm__ volatile(".rept 16; nop; .endr" : : "r"(value) : "memory");
}

static void
allocate(size_t size, unsigned int count)
{
    for (unsigned int i = 0; i < count; ++i) {
        void* pointer = malloc(size);
        if (pointer == NULL)
            abort();
        __asm__ volatile("" : : "r"(pointer) : "memory");
        free(pointer);
    }
}

int
main(void)
{
    int start[2];
    if (pipe(start) != 0)
        return 1;

    peak_fork_memory_target(0);
    pid_t child = fork();
    if (child < 0)
        return 2;
    char token = 'a';
    if (child == 0) {
        close(start[1]);
        if (read(start[0], &token, 1) != 1)
            return 3;
        allocate(CHILD_SIZE, 4 * ALLOCATIONS);
        for (unsigned int i = 0; i < 10; ++i)
            peak_fork_memory_target(i);
        return 0;
    }

    close(start[0]);
    allocate(PARENT_SIZE, ALLOCATIONS);
    if (write(start[1], &token, 1) != 1)
        return 4;
    close(start[1]);
    int status;
    pid_t reaped;
    do {
        reaped = waitpid(child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    return reaped != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}
