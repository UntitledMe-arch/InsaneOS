/* Linker script for InBoot UEFI PE/COFF application (converted with objcopy). */
OUTPUT_FORMAT("elf64-x86-64", "elf64-x86-64", "elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(efi_main)

SECTIONS
{
    . = 0x1000;
    ImageBase = 0;

    .text :
    {
        *(.text)
        *(.text.*)
        . = ALIGN(16);
    }
    _etext = .;

    . = ALIGN(4096);
    .rodata : { *(.rodata*) }

    . = ALIGN(4096);
    .data :
    {
        *(.sdata)
        *(.data*)
        *(.sbss)
        *(.bss*)
        *(COMMON)
        . = ALIGN(16);
    }
    _edata = .;

    . = ALIGN(4096);
    .reloc : { KEEP(*(.reloc)) }

    /DISCARD/ :
    {
        *(.comment)
        *(.debug*)
        *(.note*)
        *(.eh_frame)
        *(.eh_frame_hdr)
        *(.dynamic)
        *(.dynsym)
        *(.dynstr)
        *(.hash)
        *(.gnu.hash)
        *(.got)
        *(.got.plt)
        *(.rela*)
        *(.rel.*)
    }
}
