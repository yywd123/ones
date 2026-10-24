.section .text.start,"ax",@progbits
.global _start
.type _start,@function
_start:
    xor %ebp, %ebp
    and $-16, %rsp
    call ones_init
    ud2
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
