/* ring 3 入口：不做特权操作（cli 在这里是 #GP），只对齐栈后调库的入口。 */
.section .text.start,"ax",@progbits
.global module_start
.type module_start,@function
module_start:
    xor %ebp, %ebp
    and $-16, %rsp
    call child_entry
    ud2
.size module_start, .-module_start
.section .note.GNU-stack,"",@progbits
