; EFI base relocation block (no absolute fixups: all code/data references are RIP-relative).
BITS 64
section .reloc align=4
dd 0x00001000
dd 0x00000008
