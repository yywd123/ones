/* 真第三方库的装载形状：代码+只读常量一段 RX，可写数据一段 RW。
 * 单段 RWX 会被 loader 的 W^X 判据拒绝——这正是它该拒绝的东西。 */
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(module_start)
SECTIONS {
    . = 0x400000;
    .text : { *(.text.start) *(.text .text.*) }
    . = ALIGN(0x1000);
    .rodata : { *(.rodata .rodata.*) *(.data.rel.ro .data.rel.ro.*) *(.got .got.plt) }
    . = ALIGN(0x1000);
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.*) *(COMMON) }
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) *(.rela*) *(.rel.*) }
}
