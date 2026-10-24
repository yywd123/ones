OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(child_start)
SECTIONS {
    . = 0x400000;
    .text : { *(.text.start) *(.text .text.*) }
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
