.section .text.start,"ax",@progbits
.global child_start
.type child_start,@function
child_start:
    xor %ebp, %ebp
    and $-16, %rsp
    call child_entry
    ud2
.size child_start, .-child_start
.section .note.GNU-stack,"",@progbits
