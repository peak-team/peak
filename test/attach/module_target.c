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

#if defined(__x86_64__)
/* This target returns before a full entry jump can be patched. */
__asm__(".text\n"
        ".globl peak_attach_plugin_short\n"
        ".type peak_attach_plugin_short, @function\n"
        "peak_attach_plugin_short:\n"
        "push $12\n"
        "pop %rax\n"
        "ret\n"
        ".size peak_attach_plugin_short, .-peak_attach_plugin_short\n");
#endif
