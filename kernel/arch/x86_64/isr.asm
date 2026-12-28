; x86_64 ISR/IRQ stubs
BITS 64
DEFAULT REL

GLOBAL isr_stub_table
EXTERN isr_dispatch

%macro ISR_NOERR 1
GLOBAL isr_stub_%1
isr_stub_%1:
    push qword 0
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
GLOBAL isr_stub_%1
isr_stub_%1:
    push qword %1
    jmp isr_common
%endmacro

; Exceptions 0-31
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_NOERR 29
ISR_ERR   30
ISR_NOERR 31

; IRQs 32-47
%assign i 32
%rep 16
ISR_NOERR i
%assign i i+1
%endrep

; Syscall
ISR_NOERR 128

; Kernel yield
ISR_NOERR 129

isr_common:
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rdi, rsp        ; pointer to interrupt frame
    call isr_dispatch
    mov rsp, rax        ; allow scheduler to switch stack

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16         ; drop vector + error_code
    iretq

; Enter a saved interrupt frame directly (no return).
; rdi = pointer to the saved frame (same layout as isr_common expects).
GLOBAL isr_restore_frame
isr_restore_frame:
    mov rsp, rdi
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16
    iretq

SECTION .data
align 8
isr_stub_table:
%assign i 0
%rep 48
    dq isr_stub_%+i
%assign i i+1
%endrep
%rep 80
    dq 0
%endrep
    dq isr_stub_128          ; 128
    dq isr_stub_129          ; 129 (kernel yield)
%rep 126
    dq 0
%endrep
