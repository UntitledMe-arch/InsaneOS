# InsaneOS Kernel: First documention.

The InsaneOS kernel is an x86_64-bit monolithic kernel written primarily in C17, designed for UEFI-based systems.

It is the core of the InsaneOS operating system.

## Architecture

InsaneOS uses a monolithic kernel architecture. Core operating system components run within kernel space.

The kernel targets the x86_64 architecture and uses a higher-half memory layout.

## Memory Manager

InsaneOS implements its own memory management system.

It consists of three main components:

- PMM (Physical Memory Manager): Manages physical memory pages.

- VMM (Virtual Memory Manager): Manages virtual address mappings and page tables.

- Kernel Heap: Provides dynamic memory allocation for kernel components.

The system uses 4 KiB memory pages.

See the [Memory](Memory.md) file for more details. 
## System Calls

Userspace programs communicate with the kernel through a system call interface.

InsaneOS currently uses int 0x80 as its system call entry mechanism.

System calls provide access to functionality such as:
- Process management.
- Filesystem operations.
- Input and output.
- Memory information.
- System control.
See the [System calls](SystemCall.md) file for more information.
