SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.header))
        *(.text .text.*) *(.rodata .rodata.*)
        . = ALIGN(4);
        ConstructorsStart = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*))) KEEP(*(.init_array))
        ConstructorsEnd = .;
        . = ALIGN(8);
        *(.data .data.* .sdata .sdata.* .sdata2 .sdata2.*)
        . = ALIGN(4);
    }
    .bss : { *(.sbss .sbss.* .sbss2 .sbss2.* .bss .bss.* COMMON) }
    ModuleEnd = .;
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) *(.gnu*) }
}
