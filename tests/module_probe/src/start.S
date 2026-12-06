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

/* 字体字节随模块进映像（RX 段，只读）。 */
.section .rodata.font,"a",@progbits
.global module_font_start
module_font_start:
    .incbin "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
.global module_font_end
module_font_end:

.section .note.GNU-stack,"",@progbits
