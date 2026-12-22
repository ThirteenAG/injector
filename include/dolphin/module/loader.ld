SECTIONS
{
    . = 0x80001040;
    .text : { KEEP(*(.text.entry)) *(.text .text.*) *(.rodata .rodata.*) }
    .data : { *(.data .data.* .sdata .sdata.* .sbss .sbss.* .bss .bss.* COMMON) }
    ASSERT(SIZEOF(.data) == 0, "The loader's variables belong in LoaderData")
    ASSERT(. <= 0x80001300, "The loader is too large")
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) *(.gnu*) }
}
