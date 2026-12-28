OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

/* User processes live in PML4 slot 1, avoiding the kernel's identity map
 * in slot 0. The kernel maps each process in its own page table.
 * Segments are page separated and carry distinct permissions so the
 * loader can map them W^X (text RX, rodata R, data/bss RW). */
USER_BASE = 0x0000008000000000;

PHDRS
{
    text   PT_LOAD FLAGS(5); /* R X */
    rodata PT_LOAD FLAGS(4); /* R   */
    data   PT_LOAD FLAGS(6); /* R W */
}

SECTIONS
{
    . = USER_BASE;

    .text : { *(.text.entry) *(.text .text.*) } :text
    . = ALIGN(0x1000);
    .rodata : { *(.rodata .rodata.*) } :rodata
    . = ALIGN(0x1000);
    .data : { *(.data .data.* .ldata .ldata.*) } :data
    .bss : { *(COMMON) *(.bss .bss.* .lbss .lbss.*) } :data

    /DISCARD/ : { *(.comment) *(.eh_frame) *(.note*) }
}
