; InsaneOS kernel entry (x86_64, higher-half)
; Bootloader jumps here in 64-bit long mode with identity + higher-half mappings.
; RDI = pointer to boot_info_t (physical address)
; RSP = bootstrap stack (identity-mapped)
BITS 64
GLOBAL kernel_entry
GLOBAL kernel_thread_entry
GLOBAL enter_usermode
EXTERN kmain
EXTERN proc_exit
EXTERN yield

SECTION .text.entry
kernel_entry:
    cli

    ; Save boot_info pointer
    mov r15, rdi

    ; Load our own stack (higher-half virtual address)
    lea rsp, [rel stack_top]
    and rsp, -16
    xor rbp, rbp

    ; Ensure direction flag is clear
    cld

    ; Pass boot_info pointer as first arg (SysV ABI: RDI)
    mov rdi, r15
    call kmain
.hang:
    cli
    hlt
    jmp .hang

; First-entry stub for kernel threads: rdi=function, rsi=argument.
kernel_thread_entry:
    mov rax, rdi
    mov rdi, rsi
    call rax
    mov rdi, rax
    call proc_exit
    call yield
.thread_hang:
    cli
    hlt
    jmp .thread_hang

; rdi = user entry RIP, rsi = user stack RSP
enter_usermode:
    cli
    mov ax, 0x1B
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    ; iretq frame: SS, RSP, RFLAGS, CS, RIP
    mov rax, 0x1B
    push rax
    push rsi
    mov rax, 0x202
    push rax
    mov rax, 0x23
    push rax
    push rdi
    iretq

SECTION .bss
align 16
stack_bottom:
    resb 65536
stack_top:
