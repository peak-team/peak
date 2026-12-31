#if defined(__x86_64__)
    .text
    .globl peak_adjacent_target_a
    .type peak_adjacent_target_a, @function
peak_adjacent_target_a:
    mov $1, %eax
    ret
    .fill 16 - (. - peak_adjacent_target_a), 1, 0x90
    .size peak_adjacent_target_a, .-peak_adjacent_target_a

    .globl peak_adjacent_target_b
    .type peak_adjacent_target_b, @function
peak_adjacent_target_b:
    mov $2, %eax
    ret
    .fill 16 - (. - peak_adjacent_target_b), 1, 0x90
    .size peak_adjacent_target_b, .-peak_adjacent_target_b
#elif defined(__aarch64__)
    .text
    .globl peak_adjacent_target_a
    .type peak_adjacent_target_a, %function
peak_adjacent_target_a:
    mov w0, #1
    ret
    nop
    nop
    .size peak_adjacent_target_a, .-peak_adjacent_target_a

    .globl peak_adjacent_target_b
    .type peak_adjacent_target_b, %function
peak_adjacent_target_b:
    mov w0, #2
    ret
    nop
    nop
    .size peak_adjacent_target_b, .-peak_adjacent_target_b
#else
#error "adjacent target fixture supports x86-64 and AArch64 Linux"
#endif

    .section .note.GNU-stack,"",@progbits
