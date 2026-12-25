## Memory Management

InsaneOS implements its own memory management system, responsible for tracking physical memory, managing virtual address spaces, and providing dynamic memory allocation.

The memory manager is divided into three main components: the Physical Memory Manager (PMM), Virtual Memory Manager (VMM), and Kernel Heap.

### Physical Memory Manager (PMM)

The PMM manages physical memory using a bitmap-based page allocator.

- Uses 4 KiB memory pages.
- Tracks physical memory availability.
- Uses a bitmap to keep track of allocated and free pages.
- Initializes its memory information using the memory map provided by InBoot.
- Supports tracking up to 1,048,576 pages, representing a 4 GiB physical address range.

The PMM is responsible for allocating and freeing physical pages for other parts of the kernel.

### Virtual Memory Manager (VMM)

The VMM manages virtual memory and page-table mappings.

Its responsibilities include:

- Mapping virtual addresses to physical addresses.
- Unmapping virtual memory regions.
- Translating virtual addresses.
- Creating address spaces for userspace processes.
- Managing user-space memory allocations.
- Destroying process address spaces when they are no longer needed.

The VMM allows processes to have separate virtual address spaces while the kernel maintains its own memory mappings.

### Kernel Heap

The kernel heap provides dynamic memory allocation for kernel components.

Unlike the PMM, which allocates memory in physical pages, the heap provides smaller allocations of varying sizes.

The heap uses a linked-list allocator with block splitting and coalescing.

Current configuration:

| Property | Value |
|---|---:|
| Initial heap size | 1 MiB |
| Maximum heap size | 16 MiB |
| Initial allocation | 256 pages |
| Maximum allocation | 4096 pages |
| Page size | 4 KiB |

The kernel provides the following allocation functions:

- `kmalloc()` — Allocates memory.
- `kzalloc()` — Allocates and zeroes memory.
- `kfree()` — Releases allocated memory.
- `heap_stats()` — Provides heap usage statistics.

### Memory Layout

InsaneOS uses a higher-half kernel memory layout.

The kernel is linked to execute in the higher half of the virtual address space, while its physical load address is separate.

The bootloader provides the kernel with the information required to establish its memory mappings.

### Memory Management Overview

The three components work together:

1. **PMM** provides physical memory pages.
2. **VMM** manages how physical memory is mapped into virtual address spaces.
3. **Kernel Heap** uses available memory to provide dynamic allocations to kernel components.

### DMA-Coherent Memory

For device drivers that need to perform DMA (Direct Memory Access), such as VirtIO block and AHCI drivers, the kernel provides identity-mapped memory regions below 4 GiB that are accessible by both the CPU and devices:

- VirtIO virtqueue descriptors and rings
- AHCI command lists and command tables
- NVMe submission/completion queues

These regions are allocated as physically contiguous pages and are not managed by the PMM to avoid conflicts with device DMA operations.
