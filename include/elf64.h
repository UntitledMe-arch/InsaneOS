#ifndef INSANEOS_ELF64_H
#define INSANEOS_ELF64_H

#include <stdint.h>

typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) elf64_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed)) elf64_phdr_t;

#define ELF_MAGIC_BYTES 0x7F454C46u /* stored little-endian in e_ident */
#define ELFCLASS64   2
#define ELFDATA2LSB  1
#define EM_X86_64    62
#define EV_CURRENT   1
#define PT_LOAD      1
#define PF_W         2
#define PF_X         1
#define PF_R         4

#endif
