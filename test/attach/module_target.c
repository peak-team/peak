/* Leave a relocatable prefix on both Linux architectures. */
#define TARGET(name, increment) \
    __attribute__((noinline, visibility("default"))) \
    int name(int value) \
    { \
        __asm__ volatile(".rept 20; nop; .endr"); \
        return value + increment; \
    }

TARGET(peak_attach_plugin_target, 1)
TARGET(peak_attach_plugin_extra, 2)
TARGET(peak_attach_plugin_last, 3)
