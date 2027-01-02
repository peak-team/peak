.text
.macro START name
.globl \name
.type \name,@function
\name:
.endm
.macro END name
.size \name,.-\name
.endm

START peak_x86_linear
 mov $11,%eax
 ret
END peak_x86_linear

/* The landing pad leaves the loop entry at +8 beyond the 6B patch. */
START peak_x86_endbr_copy
 .byte 0xf3,0x0f,0x1e,0xfa
 xor %dl,%dl
 xor %eax,%eax
1: mov (%rdi,%rax,1),%ecx
 inc %dl
 mov %ecx,(%rsi,%rax,1)
 add $4,%rax
 cmp $4,%dl
 jb 1b
 ret
END peak_x86_endbr_copy

/* Internal conditional targets must coincide with an instruction start. */
START peak_x86_internal_mid_jcc
 .byte 0x75,0x01
 mov $0x90909090,%eax
 ret
END peak_x86_internal_mid_jcc

START peak_x86_internal_jcc
 test %edi,%edi
 je 1f
1: nop
 mov $19,%eax
 ret
END peak_x86_internal_jcc

START peak_x86_external_jcc
 test %edi,%edi
 je 1f
 nop
 mov $13,%eax
 ret
1: mov $17,%eax
 ret
END peak_x86_external_jcc

/* This read observes patch bytes: classification and attach must refuse it. */
START peak_x86_prefix_read
 movb peak_x86_prefix_read(%rip),%al
 ret
END peak_x86_prefix_read
/* In x86-64, the address-size override forms a zero-extended EIP-relative
 * address. Run these fixtures in a non-PIE executable below 4 GiB. */
START peak_x86_prefix_eip_read
 .byte 0x67,0x0f,0xb6,0x05
 .long peak_x86_prefix_eip_read - . - 4
 ret
END peak_x86_prefix_eip_read

/* The test sets GS.base=4096. This RIP-relative memory operand appears to
 * address entry-4096 without GS but actually reads the first patch byte. */
START peak_x86_prefix_gs_read
 .byte 0x65,0x0f,0xb6,0x05
 .long -4104
 ret
END peak_x86_prefix_gs_read

/* A negative register bit index can reach the first word of the entry. */
START peak_x86_indexed_bit
 btl %edi,peak_x86_indexed_bit+16(%rip)
 setc %al
 movzbl %al,%eax
 ret
 .zero 20
END peak_x86_indexed_bit

START peak_x86_external_rip_read
 movzbl outside_data(%rip),%eax
 ret
END peak_x86_external_rip_read

START peak_x86_external_eip_read
 .byte 0x67,0x0f,0xb6,0x05
 .long outside_data - . - 4
 ret
END peak_x86_external_eip_read
.p2align 5
outside_data:
 .byte 37
/* The apparent RIP memory operand of NOP performs no data access. */
START peak_x86_rip_nop
 nopl peak_x86_rip_nop(%rip)
 mov $7,%eax
 ret
END peak_x86_rip_nop
.section .note.GNU-stack,"",@progbits
