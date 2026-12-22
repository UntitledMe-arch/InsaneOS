OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

/* User processes live in PML4 slot 1, avoiding the kernel's identity map
 * in slot 0. The kernel maps each process in its own page table. */
USER_BASE = 0x0000008000000000;

SECTIONS
{
    . = USER_BASE;

    .text : { *(.text.entry) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss : { *(COMMON) *(.bss .bss.*) }

    /DISCARD/ : { *(.comment) *(.eh_frame) *(.note.gnu.build-id) }
}
