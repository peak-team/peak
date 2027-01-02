#define _GNU_SOURCE
#include <errno.h>
#include <frida-gum.h>

extern GumAddress __real__gum_unwind_broker_dispatch_translate(
    GumAddress code_address);

G_GNUC_INTERNAL GumAddress
__wrap__gum_unwind_broker_dispatch_translate(GumAddress code_address)
{
    /* The broker can change errno while waiting for its mutex during
     * application exception unwinding. Preserve the application's value. */
    int saved_errno = errno;
    GumAddress translated =
        __real__gum_unwind_broker_dispatch_translate(code_address);
    errno = saved_errno;
    return translated;
}
