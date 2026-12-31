/* A real user C translation unit can be built without exception tables.
 * Its registered cancellation cleanup must observe normal application
 * state irrespective of the profiler's unwind-only restoration. */
#include <pthread.h>
void peak_test_run_cancel_scope(void (*cleanup)(void*), void (*body)(void*))
{
    pthread_cleanup_push(cleanup, 0);
    body(0);
    pthread_cleanup_pop(0);
}
