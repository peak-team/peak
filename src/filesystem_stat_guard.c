#ifdef _FILE_OFFSET_BITS
#undef _FILE_OFFSET_BITS
#endif
#define _GNU_SOURCE
#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE
#endif
#include "internal/filesystem_stat_guard.h"
#if defined(PEAK_ATTACH_RUNTIME) && defined(__linux__)
#include "detach_controller.h"
#include "internal/gum_module_mutation.h"
#include "logging.h"
#endif
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#if defined(__linux__)
#include "internal/exec_raw_syscall.h"
#include <dlfcn.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>
/* One atomic word contains fork generation, reader count and closed admission.
 * Closing entry preserves existing readers; active-reader wait has a 16 ms
 * deadline before deferring without a signal or ptrace stop. A completed drain
 * remains safe after writer scheduling delay. Nested queries on
 * an admitted thread retain that thread's outer reader, preventing self-wait.
 * Gate reopening still precedes backend release acknowledgements.
 *
 * Wrappers preserve return/errno and never retry EINTR. The delegate runs
 * with the caller's mask and cancellation state. Short admission/release
 * transitions block signals (including libc cancellation); signals are not
 * blocked while waiting for entry. Cancellation unwinds admission; siglongjmp
 * may leak a reader, causing bounded safe deferral. Raw/hidden libc calls and
 * preexisting late aborted private signal delivery remain outside this normal-stop protection.
 */
#define STOP_BIT (UINT64_C(1) << 31)
#define COUNT_MASK (STOP_BIT - 1)
#define GENERATION_SHIFT 32
#define DRAIN_BUDGET_NS 16000000L
#ifndef __EXCEPTIONS
#error "filesystem-stat guard requires unwind cleanup (-fexceptions)"
#endif
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0),
               "filesystem-stat admission requires lock-free 64-bit atomics");
_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2,
               "filesystem-stat TLS publication requires lock-free pointers");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
               "filesystem-stat TLS reservations require lock-free atomics");
static _Atomic uint64_t regions;
/* Reader bookkeeping uses four stable 8-byte records and an 8-byte
 * control word.
 * Record: generation[0:31], previous index[32:34], used[35], admitted[36].
 * Control: head index[0:2], writer[4], poison[5], saturated[6],
 * controller depth[7:31], shared writer/poison generation[32:63]. Index 0 is
 * the empty-list/overflow sentinel; valid record indices are 1 through 4.
 * Permanent poison excludes writer admission, so their epochs can share bits.
 */
#define TOKEN_CAPACITY 4
#define INDEX_MASK UINT64_C(7)
#define TOKEN_PREVIOUS_SHIFT 32
#define TOKEN_USED (UINT64_C(1) << 35)
#define TOKEN_ADMITTED (UINT64_C(1) << 36)
#define TOKEN_GENERATION_MASK UINT64_C(0xffffffff)
#define CONTROL_WRITER (UINT64_C(1) << 4)
#define CONTROL_POISON (UINT64_C(1) << 5)
#define CONTROL_SATURATED (UINT64_C(1) << 6)
#define CONTROL_DEPTH_SHIFT 7
#define CONTROL_DEPTH_MASK UINT64_C(0xffffff80)
#define CONTROL_GENERATION_MASK UINT64_C(0xffffffff00000000)
_Static_assert(TOKEN_CAPACITY <= INDEX_MASK, "filesystem-stat token index range");
static _Thread_local _Atomic uint64_t tokens[TOKEN_CAPACITY];
static _Thread_local _Atomic uint64_t control;
static _Atomic unsigned long deferred_stops;
static uint64_t
update_control(uint64_t mask, uint64_t value)
{
    uint64_t old = atomic_load_explicit(&control, memory_order_seq_cst);
    while (!atomic_compare_exchange_weak_explicit(
        &control, &old, (old & ~mask) | (value & mask), memory_order_seq_cst,
        memory_order_seq_cst))
    {
    }
    return old;
}
static unsigned
reserve_token(void)
{
    for (unsigned i = 0; i < TOKEN_CAPACITY; ++i)
    {
        uint64_t old = atomic_load_explicit(&tokens[i], memory_order_seq_cst);
        while (!(old & TOKEN_USED))
            if (atomic_compare_exchange_weak_explicit(
                    &tokens[i], &old, TOKEN_USED, memory_order_seq_cst,
                    memory_order_seq_cst))
                return i + 1;
    }
    return 0;
}
static pthread_once_t resolve_once = PTHREAD_ONCE_INIT;
static _Atomic int resolved;
static int fork_safe;
struct statfs_delegates
{
    int (*statfs)(const char *, struct statfs *);
    int (*fstatfs)(int, struct statfs *);
    int (*statfs64)(const char *, struct statfs64 *);
    int (*fstatfs64)(int, struct statfs64 *);
};
static struct statfs_delegates next;
/* Pass the current thread's cold lookup results to the once callback.
 * Recursive calls before publication use the raw bootstrap operation. */
static _Thread_local _Atomic(const struct statfs_delegates *) resolving;
#ifdef PEAK_FILESYSTEM_STAT_GUARD_TESTING
static void (*child_reset_hook)(void);
void peak_filesystem_stat_guard_test_child_hook(void (*hook)(void))
{
    child_reset_hook = hook;
}
uint64_t peak_filesystem_stat_guard_test_state(void)
{
    return atomic_load_explicit(&regions, memory_order_seq_cst);
}
#endif
/* Use the kernel mask, including libc's private cancellation signal, not
 * the public signal policy. Both directions use SIG_SETMASK with a nonnull
 * oldset, so operation/oldset-shape filters treat acquisition and restore
 * alike. A more restrictive or later filter can still defeat restoration.
 * When masking is unavailable, continue without changing thread state;
 * interrupting a partially completed lease may cause conservative deferral. */
static int
block_signals(uint64_t *previous)
{
    const uint64_t all = UINT64_MAX;
    int blocked = peak_exec_raw_syscall6(SYS_rt_sigprocmask, SIG_SETMASK,
                                         (long)&all, (long)previous, sizeof(all), 0, 0) == 0;
#ifdef PEAK_FILESYSTEM_STAT_GUARD_TESTING
    extern void peak_guard_test_signals_blocked(void);
    if (blocked) peak_guard_test_signals_blocked();
#endif
    return blocked;
}

static void
restore_signals(const uint64_t *previous)
{
    uint64_t discarded;
    if (peak_exec_raw_syscall6(SYS_rt_sigprocmask, SIG_SETMASK,
                               (long)previous, (long)&discarded, sizeof(*previous), 0, 0) != 0)
        abort();
}

static void
publish_functions(void)
{
    next = *atomic_load_explicit(&resolving, memory_order_relaxed);
    /* Register before any reader admission, independently of controller init. */
    fork_safe =
        pthread_atfork(NULL, NULL, peak_filesystem_stat_guard_after_fork_child) == 0;
    atomic_store_explicit(&resolved, 1, memory_order_release);
}
static void
initialize(void)
{
    if (atomic_load_explicit(&resolved, memory_order_acquire) ||
        atomic_load_explicit(&resolving, memory_order_relaxed))
        return;

    int saved = errno;
    struct statfs_delegates found;
    atomic_store_explicit(&resolving, &found, memory_order_relaxed);
#ifdef PEAK_ATTACH_RUNTIME
    /* This DSO is loaded after libc, so RTLD_NEXT cannot find earlier libc
     * entries. Attached wrappers have private names and cannot resolve here. */
    void *scope = RTLD_DEFAULT;
#else
    void *scope = RTLD_NEXT;
#endif
    /* A constructor can call statfs while holding the loader lock. Resolve
     * before acquiring the once so a peer waiting on dlsym cannot block it.
     * Leave signals enabled across lookup, which can wait on the loader lock. */
    found.statfs = dlsym(scope, "statfs");
    found.fstatfs = dlsym(scope, "fstatfs");
    found.statfs64 = dlsym(scope, "statfs64");
    found.fstatfs64 = dlsym(scope, "fstatfs64");
    uint64_t previous;
    int blocked = block_signals(&previous);
    (void)pthread_once(&resolve_once, publish_functions);
    atomic_store_explicit(&resolving, NULL, memory_order_relaxed);
    if (blocked) restore_signals(&previous);
    errno = saved;
}
static unsigned
word_generation(uint64_t word)
{
    return (unsigned)(word >> GENERATION_SHIFT);
}
static int
enter_region_once(unsigned *token)
{
    uint64_t state = atomic_load_explicit(&control, memory_order_seq_cst);
    if ((state & CONTROL_DEPTH_MASK) &&
        (!(state & CONTROL_SATURATED) || (state & CONTROL_WRITER)))
        return 1;
    if (!*token) *token = reserve_token();
    unsigned index = *token;
    uint64_t old = atomic_load_explicit(&regions, memory_order_seq_cst);
    unsigned generation = word_generation(old);
    state = atomic_load_explicit(&control, memory_order_seq_cst);
    if (!index && (state & CONTROL_POISON) && word_generation(state) == generation)
        return 1;
    unsigned head = (unsigned)(state & INDEX_MASK);
    uint64_t head_token = head ? atomic_load_explicit(
        &tokens[head - 1], memory_order_seq_cst) : 0;
    int nested = (head_token & TOKEN_ADMITTED) &&
                 (unsigned)(head_token & TOKEN_GENERATION_MASK) == generation;
    /* Exhaustion during normal nesting borrows the counted outer query.
     * Cancellation unwinds it last; a nonlocal exit leaves its stable
     * admitted record counted, so even a stale head remains fail closed.
     * Fork preserves and retags that record before returning to this call. */
    if (!index && nested)
        return 1;
    if (((old & STOP_BIT) && !nested) || (old & COUNT_MASK) == COUNT_MASK)
        return -1; /* Wait outside the signal-masked transition. */
    if (!atomic_compare_exchange_weak_explicit(
            &regions, &old, old + 1, memory_order_seq_cst, memory_order_seq_cst))
        return 0;
    if (!index)
    {
        /* A permanent reader preserves query semantics after nonlocal exits
         * exhaust records. Later calls reuse it instead of growing count. */
        update_control(CONTROL_GENERATION_MASK | CONTROL_POISON,
                       ((uint64_t)generation << GENERATION_SHIFT) | CONTROL_POISON);
        state = atomic_load_explicit(&control, memory_order_seq_cst);
        if ((state & CONTROL_POISON) && word_generation(state) == word_generation(
                atomic_load_explicit(&regions, memory_order_seq_cst)))
            return 1;
        return 0;
    }
    state = atomic_load_explicit(&control, memory_order_seq_cst);
    uint64_t metadata = generation | TOKEN_USED | TOKEN_ADMITTED |
                        ((state & INDEX_MASK) << TOKEN_PREVIOUS_SHIFT);
    atomic_store_explicit(&tokens[index - 1], metadata, memory_order_seq_cst);
    update_control(INDEX_MASK, index);
    /* Child reset preserves published live records; a fork before head
     * publication invalidates this admission and requires readmission. */
    metadata = atomic_load_explicit(&tokens[index - 1], memory_order_seq_cst);
    if ((unsigned)(metadata & TOKEN_GENERATION_MASK) != word_generation(
            atomic_load_explicit(&regions, memory_order_seq_cst)))
    {
        update_control(INDEX_MASK, (metadata >> TOKEN_PREVIOUS_SHIFT) & INDEX_MASK);
        atomic_fetch_and_explicit(&tokens[index - 1], ~TOKEN_ADMITTED, memory_order_seq_cst);
        return 0;
    }
    return 1;
}

static void
enter_region(unsigned *token)
{
    for (;;)
    {
        uint64_t previous;
        int blocked = block_signals(&previous);
        int entered = enter_region_once(token);
        /* A nonlocal exit while waiting must leave no unadmitted reservation. */
        if (entered <= 0 && *token)
        {
            atomic_store_explicit(&tokens[*token - 1], 0, memory_order_seq_cst);
            *token = 0;
        }
        if (blocked) restore_signals(&previous);
        if (entered > 0) return;
        if (entered < 0)
        {
            /* A peer waiting here must remain interruptible by the STOP
             * signal and application handlers. Do not hold the raw mask. */
            uint64_t state;
            do {
                (void)sched_yield();
                state = atomic_load_explicit(&regions, memory_order_seq_cst);
            } while ((state & STOP_BIT) || (state & COUNT_MASK) == COUNT_MASK);
        }
    }
}
static void
leave_region(unsigned index)
{
    uint64_t metadata = atomic_load_explicit(&tokens[index - 1], memory_order_seq_cst);
    if (!(metadata & TOKEN_ADMITTED))
        return;
    /* Revoke nested eligibility before dropping the last reader. */
    update_control(INDEX_MASK, (metadata >> TOKEN_PREVIOUS_SHIFT) & INDEX_MASK);
    atomic_fetch_and_explicit(&tokens[index - 1], ~TOKEN_ADMITTED, memory_order_seq_cst);
    unsigned generation = (unsigned)(atomic_load_explicit(
        &tokens[index - 1], memory_order_seq_cst) & TOKEN_GENERATION_MASK);
    uint64_t current = atomic_load_explicit(&regions, memory_order_seq_cst);
    while (word_generation(current) == generation && (current & COUNT_MASK))
    {
        if (atomic_compare_exchange_weak_explicit(
                &regions, &current, current - 1, memory_order_seq_cst,
                memory_order_seq_cst))
            break;
    }
}
int
peak_filesystem_stat_guard_try_stop(void)
{
    int saved = errno;
    initialize();
    uint64_t current = atomic_load_explicit(&regions, memory_order_seq_cst);
    unsigned generation = word_generation(current);
    int gate_closed = 0;
    struct timespec start, now;
    uint64_t state = atomic_load_explicit(&control, memory_order_seq_cst);
    unsigned head = (unsigned)(state & INDEX_MASK);
    uint64_t head_token = head ? atomic_load_explicit(
        &tokens[head - 1], memory_order_seq_cst) : 0;
    if (!atomic_load_explicit(&resolved, memory_order_acquire) || !fork_safe ||
        (state & (CONTROL_WRITER | CONTROL_POISON | CONTROL_SATURATED)) ||
        ((head_token & TOKEN_ADMITTED) &&
         (unsigned)(head_token & TOKEN_GENERATION_MASK) == generation) ||
        clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        goto deferred;
    for (;;)
    {
        if ((current & STOP_BIT) || word_generation(current) != generation)
            goto deferred;
        if (atomic_compare_exchange_weak_explicit(
                &regions, &current, current | STOP_BIT, memory_order_seq_cst,
                memory_order_seq_cst))
        {
            gate_closed = 1;
            break;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
            (now.tv_sec - start.tv_sec) * 1000000000LL +
                now.tv_nsec - start.tv_nsec >= DRAIN_BUDGET_NS)
            goto deferred;
    }
    /* Fork can occur between global gate closure and ownership publication.
     * Do not overwrite a child's poison epoch with stale writer ownership. */
    for (;;)
    {
        state = atomic_load_explicit(&control, memory_order_seq_cst);
        if ((state & CONTROL_POISON) || word_generation(
                atomic_load_explicit(&regions, memory_order_seq_cst)) != generation)
            goto deferred;
        uint64_t next = (state & ~CONTROL_GENERATION_MASK) |
                        ((uint64_t)generation << GENERATION_SHIFT) | CONTROL_WRITER;
        if (atomic_compare_exchange_weak_explicit(
                &control, &state, next, memory_order_seq_cst, memory_order_seq_cst))
            break;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
            (now.tv_sec - start.tv_sec) * 1000000000LL +
                now.tv_nsec - start.tv_nsec >= DRAIN_BUDGET_NS)
            goto deferred;
    }
    for (;;)
    {
        current = atomic_load_explicit(&regions, memory_order_seq_cst);
        if (word_generation(current) != generation)
            goto deferred;
        /* A descheduled writer may observe completed drain after its budget.
         * The closed, same-generation zero-reader gate is already safe. */
        if (!(current & COUNT_MASK))
        {
            errno = saved;
            return 1;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
            (now.tv_sec - start.tv_sec) * 1000000000LL +
                now.tv_nsec - start.tv_nsec >= DRAIN_BUDGET_NS)
        {
            peak_filesystem_stat_guard_resume();
            gate_closed = 0;
            goto deferred;
        }
        (void)sched_yield();
    }
deferred:
    if (gate_closed)
    {
        current = atomic_load_explicit(&regions, memory_order_seq_cst);
        while (word_generation(current) == generation && (current & STOP_BIT))
            if (atomic_compare_exchange_weak_explicit(
                    &regions, &current, current & ~STOP_BIT, memory_order_seq_cst,
                    memory_order_seq_cst))
                break;
    }
    state = atomic_load_explicit(&control, memory_order_seq_cst);
    while ((state & CONTROL_WRITER) && word_generation(state) == generation &&
           word_generation(atomic_load_explicit(&regions, memory_order_seq_cst)) != generation)
        if (atomic_compare_exchange_weak_explicit(
                &control, &state, state & ~CONTROL_WRITER, memory_order_seq_cst,
                memory_order_seq_cst))
            break;
    atomic_fetch_add_explicit(&deferred_stops, 1, memory_order_relaxed);
    errno = saved;
    return 0;
}
__attribute__((visibility("default"))) unsigned long
peak_filesystem_stat_guard_deferred_stop_count(void)
{
    return atomic_load_explicit(&deferred_stops, memory_order_relaxed);
}
void
peak_filesystem_stat_guard_resume(void)
{
    uint64_t state = atomic_fetch_and_explicit(&control, ~CONTROL_WRITER, memory_order_seq_cst);
    if (!(state & CONTROL_WRITER))
        return;
    unsigned generation = word_generation(state);
    uint64_t current = atomic_load_explicit(&regions, memory_order_seq_cst);
    while (word_generation(current) == generation && (current & STOP_BIT))
        if (atomic_compare_exchange_weak_explicit(
                &regions, &current, current & ~STOP_BIT, memory_order_seq_cst,
                memory_order_seq_cst))
            break;
}
void
peak_filesystem_stat_guard_controller_enter(void)
{
    uint64_t state = atomic_load_explicit(&control, memory_order_seq_cst);
    for (;;)
    {
        uint64_t next = state;
        if ((state & CONTROL_DEPTH_MASK) == CONTROL_DEPTH_MASK)
            next |= CONTROL_SATURATED;
        else if (!(state & CONTROL_SATURATED))
            next += UINT64_C(1) << CONTROL_DEPTH_SHIFT;
        if (atomic_compare_exchange_weak_explicit(
                &control, &state, next, memory_order_seq_cst, memory_order_seq_cst))
            break;
    }
}
void
peak_filesystem_stat_guard_controller_leave(void)
{
    uint64_t state = atomic_load_explicit(&control, memory_order_seq_cst);
    while ((state & CONTROL_DEPTH_MASK) && !(state & CONTROL_SATURATED))
        if (atomic_compare_exchange_weak_explicit(
                &control, &state, state - (UINT64_C(1) << CONTROL_DEPTH_SHIFT),
                memory_order_seq_cst, memory_order_seq_cst))
            break;
    /* Saturation never carries into flags/epoch. Future stops fail closed and
     * ordinary queries cannot bypass admission after current ownership ends. */
}
void
peak_filesystem_stat_guard_controller_after_fork_child(void)
{
    /* The controller's atfork registration can precede lazy query resolution.
     * Its child mutex is reset rather than unlocked: discard the matching
     * inherited bypass scope without resolving symbols inside the callback.
     * Reader generations remain owned by the guard's separate child callback. */
    update_control(CONTROL_DEPTH_MASK | CONTROL_SATURATED, 0);
}
void
peak_filesystem_stat_guard_after_fork_child(void)
{
    update_control(CONTROL_WRITER | CONTROL_DEPTH_MASK | CONTROL_SATURATED, 0);
    atomic_fetch_and_explicit(&regions, ~STOP_BIT, memory_order_seq_cst);
    for (;;)
    {
        uint64_t previous = atomic_load_explicit(&regions, memory_order_seq_cst);
        unsigned generation = word_generation(previous) + 1U;
        uint64_t state = update_control(CONTROL_GENERATION_MASK,
                                       (uint64_t)generation << GENERATION_SHIFT);
        uint64_t live_readers = (state & CONTROL_POISON) ? 1 : 0;
        unsigned index = (unsigned)(state & INDEX_MASK);
        while (index)
        {
            uint64_t metadata = atomic_load_explicit(&tokens[index - 1], memory_order_seq_cst);
            if (metadata & TOKEN_ADMITTED)
            {
                while (!atomic_compare_exchange_weak_explicit(
                    &tokens[index - 1], &metadata,
                    (metadata & ~TOKEN_GENERATION_MASK) | generation,
                    memory_order_seq_cst, memory_order_seq_cst))
                {
                }
                ++live_readers;
            }
            index = (unsigned)((metadata >> TOKEN_PREVIOUS_SHIFT) & INDEX_MASK);
        }
#ifdef PEAK_FILESYSTEM_STAT_GUARD_TESTING
        if (child_reset_hook)
            child_reset_hook();
#endif
        if (atomic_compare_exchange_weak_explicit(
                &regions, &previous,
                ((uint64_t)generation << GENERATION_SHIFT) | live_readers,
                memory_order_seq_cst, memory_order_seq_cst))
            break;
    }
}
/* Bootstrap recursion uses the kernel ABI only where native and 64-bit layouts match.
 * Normal published calls always use libc, preserving its ABI and signal semantics. */
#if defined(__x86_64__) || defined(__aarch64__)
_Static_assert(sizeof(struct statfs) == sizeof(struct statfs64),
               "statfs bootstrap ABI");
#define RAW_STATFS(path, buf) ((int)syscall(SYS_statfs, path, buf))
#define RAW_FSTATFS(fd, buf) ((int)syscall(SYS_fstatfs, fd, buf))
#else
#define RAW_STATFS(path, buf) (errno = ENOSYS, -1)
#define RAW_FSTATFS(fd, buf) (errno = ENOSYS, -1)
#endif
/* Cleanup belongs to an unwind-only outer frame, never a glibc
 * pthread_cleanup_push record that a siglongjmp could leave on a dead stack.
 * A nonlocal exit can conservatively abandon a reader; it cannot corrupt
 * the application's later cancellation or modify its cancellation state. */
static void
cleanup_region(unsigned *token)
{
    unsigned index = *token;
    if (!index)
        return;
    int saved = errno;
    uint64_t previous;
    int blocked = block_signals(&previous);
    leave_region(index);
    atomic_store_explicit(&tokens[index - 1], 0, memory_order_seq_cst);
    *token = 0;
    if (blocked) restore_signals(&previous);
    errno = saved;
}
#ifdef PEAK_ATTACH_RUNTIME
#define GUARD_WRAPPER_NAME(name) peak_attach_guard_##name
#define GUARD_WRAPPER_SCOPE static
#else
#define GUARD_WRAPPER_NAME(name) name
#define GUARD_WRAPPER_SCOPE __attribute__((visibility("default")))
#endif
#define WRAP(name, argtype, buftype, raw)                                         \
    static __attribute__((noinline)) int guarded_##name(                          \
        argtype arg, buftype *buf, unsigned *token)                               \
    {                                                                            \
        int incoming = errno;                                                    \
        int ready = atomic_load_explicit(&resolved, memory_order_acquire);        \
        if (!ready && atomic_load_explicit(&resolving, memory_order_relaxed))     \
            return raw(arg, buf);                                                \
        if (!ready) initialize();                                                \
        enter_region(token);                                                     \
        errno = incoming;                                                        \
        int rc = next.name ? next.name(arg, buf) : raw(arg, buf);                 \
        cleanup_region(token);                                                   \
        return rc;                                                               \
    }                                                                            \
    GUARD_WRAPPER_SCOPE int GUARD_WRAPPER_NAME(name)(argtype arg, buftype *buf)    \
    {                                                                            \
        unsigned token __attribute__((cleanup(cleanup_region))) = 0;            \
        return guarded_##name(arg, buf, &token);                                 \
    }
WRAP(statfs, const char *, struct statfs, RAW_STATFS)
WRAP(fstatfs, int, struct statfs, RAW_FSTATFS)
WRAP(statfs64, const char *, struct statfs64, RAW_STATFS)
WRAP(fstatfs64, int, struct statfs64, RAW_FSTATFS)

#ifdef PEAK_ATTACH_RUNTIME
static _Atomic(uintptr_t) guarded_entries[4];

int
peak_filesystem_stat_guard_owns_address(const void *address)
{
    for (size_t i = 0; i < G_N_ELEMENTS(guarded_entries); i++)
        if ((uintptr_t) address != 0 && (uintptr_t) address ==
            atomic_load_explicit(&guarded_entries[i], memory_order_acquire))
            return 1;
    return 0;
}

int
peak_filesystem_stat_guard_attach(void)
{
    const char *names[] = {"statfs", "fstatfs", "statfs64", "fstatfs64"};
    gpointer wrappers[] = {peak_attach_guard_statfs, peak_attach_guard_fstatfs,
        peak_attach_guard_statfs64, peak_attach_guard_fstatfs64};
    gpointer targets[4], originals[4] = {NULL};
    size_t owners[4], unique_count = 0, prepared_count = 0;
    gboolean installed[4] = {FALSE}, success = TRUE;
    PeakDetachRequest requests[4] = {0};
    PeakDetachBatchResult results[4] = {0};
    PeakDetachStatus status = PEAK_DETACH_STATUS_ERROR;
    GumInterceptor *guard_interceptor;
    int saved_errno = errno;

    initialize();
    if (!atomic_load_explicit(&resolved, memory_order_acquire) || !fork_safe) {
        errno = saved_errno;
        return 0;
    }
    targets[0] = (gpointer) next.statfs;
    targets[1] = (gpointer) next.fstatfs;
    targets[2] = (gpointer) next.statfs64;
    targets[3] = (gpointer) next.fstatfs64;
    guard_interceptor = gum_interceptor_obtain();
    /* 64-bit libc commonly exports each native/64 pair at the same entry.
     * Replace each address once; the ABI equality above covers those aliases. */
    for (size_t i = 0; i < G_N_ELEMENTS(targets); i++) {
        if (targets[i] == NULL) {
            /* Native APIs are required; optional explicit-64 aliases can be
             * absent on non-glibc systems. Never replace a null address. */
            if (i < 2)
                success = FALSE;
            owners[i] = SIZE_MAX;
            continue;
        }
        size_t owner;
        for (owner = 0; owner < unique_count; owner++)
            if (requests[owner].function_address == targets[i])
                break;
        owners[i] = owner;
        if (owner != unique_count)
            continue;
        requests[unique_count] = (PeakDetachRequest){
            .hook_id = SIZE_MAX - 48 - unique_count,
            .symbol_name = names[i],
            .function_address = targets[i],
            .interceptor = guard_interceptor,
            .operation = PEAK_DETACH_OPERATION_REPLACE,
            .replacement_function = wrappers[i],
            .original_function = &originals[unique_count],
        };
        unique_count++;
    }
    if (!success || unique_count == 0) {
        g_object_unref(guard_interceptor);
        errno = saved_errno;
        return 0;
    }
    /* A preexisting caller may be stopped inside the short libc syscall
     * prologue. No hook has been installed yet, so resume a partial window and
     * retry boundedly rather than making safe attachment depend on one sample. */
    for (unsigned attempt = 0; ; attempt++) {
        prepared_count = 0;
        memset(results, 0, sizeof(results));
        peak_gum_module_mutation_begin();
        gboolean prepared = peak_detach_controller_prepare_hook_mutation_batch(
            requests, unique_count, results, &prepared_count, &status);
        if (prepared && prepared_count == unique_count)
            break;
        PeakDetachStatus prepare_status = status;
        if (prepared &&
            !peak_detach_controller_finish_hook_mutation_batch(&status))
            peak_detach_controller_abort_after_failed_finish(
                "filesystem-stat attach refusal", status);
        peak_gum_module_mutation_end();
        gboolean retryable = prepare_status == PEAK_DETACH_STATUS_SAFE ||
            prepare_status == PEAK_DETACH_STATUS_CLASSIFY_FAILED ||
            prepare_status == PEAK_DETACH_STATUS_TIMEOUT ||
            prepare_status == PEAK_DETACH_STATUS_FILESYSTEM_STAT_BUSY;
        if (!retryable || attempt == 15) {
            peak_log_warn("[peak] filesystem-stat guards could not obtain a safe attach window (%s; prepared %zu/%zu)\n",
                          peak_detach_controller_status_string(prepare_status),
                          prepared_count, unique_count);
            g_object_unref(guard_interceptor);
            errno = saved_errno;
            return 0;
        }
        g_usleep(1000);
    }
    gboolean staged = peak_detach_controller_current_mutation_uses_physical_patch();
    if (!staged) gum_interceptor_begin_transaction(guard_interceptor);
    for (size_t i = 0; i < unique_count; i++) {
        /* Standard replacements retain Gum's recursion protection during
         * late TLS first touch and preserve the libc call through a trampoline. */
        installed[i] = staged || gum_interceptor_replace(guard_interceptor,
            requests[i].function_address, requests[i].replacement_function,
            &originals[i], NULL) == GUM_REPLACE_OK;
        success = success && installed[i];
    }
    if (!success) {
        for (size_t i = 0; i < unique_count; i++)
            if (installed[i])
                gum_interceptor_revert(guard_interceptor,
                                       requests[i].function_address);
    } else {
        next.statfs = (int (*)(const char *, struct statfs *)) originals[owners[0]];
        next.fstatfs = (int (*)(int, struct statfs *)) originals[owners[1]];
        if (owners[2] != SIZE_MAX)
            next.statfs64 = (int (*)(const char *, struct statfs64 *)) originals[owners[2]];
        if (owners[3] != SIZE_MAX)
            next.fstatfs64 = (int (*)(int, struct statfs64 *)) originals[owners[3]];
    }
    if (!staged) gum_interceptor_end_transaction(guard_interceptor);
    if (!peak_detach_controller_finish_hook_mutation_batch(&status))
        peak_detach_controller_abort_after_failed_finish(
            "filesystem-stat attach finish", status);
    peak_gum_module_mutation_end();
    if (!success)
        peak_log_warn("[peak] filesystem-stat replacement failed; attachment was rolled back\n");
    else
        for (size_t i = 0; i < G_N_ELEMENTS(targets); i++)
            atomic_store_explicit(&guarded_entries[i], (uintptr_t) targets[i],
                                  memory_order_release);
    /* Gum owns the installed replacement contexts; the library and guard
     * state remain resident until process exit. Never revert these guards
     * before the last PEAK physical stop window has completed. */
    g_object_unref(guard_interceptor);
    errno = saved_errno;
    return success;
}
#endif
#else
unsigned long
peak_filesystem_stat_guard_deferred_stop_count(void)
{
    return 0;
}
int
peak_filesystem_stat_guard_try_stop(void)
{
    return 1;
}
void
peak_filesystem_stat_guard_resume(void)
{
}
void
peak_filesystem_stat_guard_controller_enter(void)
{
}
void
peak_filesystem_stat_guard_controller_leave(void)
{
}
void
peak_filesystem_stat_guard_controller_after_fork_child(void)
{
}
void
peak_filesystem_stat_guard_after_fork_child(void)
{
}
#endif

#if defined(PEAK_ATTACH_RUNTIME) && !defined(__linux__)
int peak_filesystem_stat_guard_attach(void)
{
    return 1;
}
int peak_filesystem_stat_guard_owns_address(const void *address)
{
    (void) address;
    return 0;
}
#endif
