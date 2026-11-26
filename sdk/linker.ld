/* MuOS SDK linker script: classic i386 Linux ET_EXEC layout. */
ENTRY(_start)

SECTIONS
{
    . = 0x08048000;

    .text : { *(.text.start) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
