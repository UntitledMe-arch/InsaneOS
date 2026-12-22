/*
 * InBoot - InsaneOS UEFI Bootloader
 * Loads /kernel.elf and /cfs.img from the boot volume, sets up paging,
 * gathers boot info, exits boot services, and jumps to the kernel.
 * Silent on success; prints only warnings/errors.
 */
#include "efi.h"
#include "boot_info.h"

/* GUIDs */
EFI_GUID gEfiLoadedImageProtocolGuid = {0x5B1B31A1,0x9562,0x11d2,{0x8E,0x3F,0,0xA0,0xC9,0x69,0x72,0x3B}};
EFI_GUID gEfiSimpleFileSystemProtocolGuid = {0x964e5b22,0x6459,0x11d2,{0x8e,0x39,0,0xa0,0xc9,0x69,0x72,0x3b}};
/* EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID: 9042a9de-23dc-4a38-96fb-7aded080516a */
EFI_GUID gEfiGraphicsOutputProtocolGuid = {0x9042a9de,0x23dc,0x4a38,{0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a}};
EFI_GUID gEfiFileInfoGuid = {0x09576e92,0x6d3f,0x11d2,{0x8e,0x39,0,0xa0,0xc9,0x69,0x72,0x3b}};
EFI_GUID gEfiAcpi20TableGuid = {0x8868e871,0xe4f1,0x11d3,{0xbc,0x22,0,0x80,0xc7,0x3c,0x88,0x81}};
EFI_GUID gEfiAcpi10TableGuid = {0xeb9d2d30,0x2d88,0x11d3,{0x9a,0x16,0,0x90,0x27,0x3f,0xc1,0x4d}};

/* Verify the hand-written UEFI table layouts against the UEFI spec:
 * EFI_TABLE_HEADER is 24 bytes and every service is one pointer. */
_Static_assert(offsetof(EFI_SYSTEM_TABLE, BootServices) == 96, "EFI_SYSTEM_TABLE layout mismatch");
_Static_assert(offsetof(EFI_BOOT_SERVICES, HandleProtocol) == 152, "EFI_BOOT_SERVICES.HandleProtocol mismatch");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateHandleBuffer) == 312, "EFI_BOOT_SERVICES.LocateHandleBuffer mismatch");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateProtocol) == 320, "EFI_BOOT_SERVICES.LocateProtocol mismatch");

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;
static EFI_HANDLE gImage;

static void eprint(const char *s) {
    /* convert ASCII to CHAR16 on stack */
    CHAR16 buf[2];
    buf[1] = 0;
    if (!ST || !ST->ConOut) return;
    for (; *s; s++) {
        buf[0] = (CHAR16)(unsigned char)*s;
        ST->ConOut->OutputString(ST->ConOut, buf);
    }
}
static void eprint_hex(uint64_t v) {
    char tmp[17]; const char *d="0123456789abcdef"; int i=0;
    if(v==0){eprint("0");return;}
    while(v){ tmp[i++]=d[v&0xf]; v>>=4; }
    eprint("0x"); while(i--){ char s[2]={tmp[i],0}; eprint(s);}    
}
static void eprint_num(uint64_t v) {
    char tmp[21]; int i = 0;
    if (v == 0) { eprint("0"); return; }
    while (v) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i--) { char s[2] = { tmp[i], 0 }; eprint(s); }
}

static void fatal(const char *msg) {
    eprint("inboot: error: "); eprint(msg); eprint("\r\n");
    if (BS) BS->Stall(5000000);
    if (BS) BS->Exit(gImage, EFI_LOAD_ERROR, 0, NULL);
    for(;;);
}
static void warn(const char *msg) {
    eprint("inboot: "); eprint(msg); eprint("\r\n");
}

static void *memset(void *d, int c, size_t n){ unsigned char *p=d; while(n--) *p++=(unsigned char)c; return d; }
static void *memcpy(void *d, const void *s, size_t n){ unsigned char *p=d; const unsigned char *q=s; while(n--) *p++=*q++; return d; }

/* Extract the bit width and shift of a pixel channel mask. */
static void mask_info(uint32_t mask, uint32_t *size, uint32_t *shift) {
    uint32_t s = 0;
    if (!mask) { *size = 0; *shift = 0; return; }
    while (s < 32 && !((mask >> s) & 1u)) s++;
    uint32_t m = mask >> s, n = 0;
    while (m & 1u) { n++; m >>= 1; }
    *size = n; *shift = s;
}

static const char *pixel_format_name(EFI_GRAPHICS_PIXEL_FORMAT f) {
    switch (f) {
    case PixelRedGreenBlueReserved8BitPerColor: return "RGBX";
    case PixelBlueGreenRedReserved8BitPerColor: return "BGRX";
    case PixelBitMask: return "BITMASK";
    case PixelBltOnly: return "BLT_ONLY";
    default: return "UNKNOWN";
    }
}

/* Locate GOP via LocateProtocol, falling back to handle enumeration. */
static EFI_GRAPHICS_OUTPUT_PROTOCOL *locate_gop(void) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    EFI_STATUS st = BS->LocateProtocol(&gEfiGraphicsOutputProtocolGuid, NULL, (void**)&gop);
    eprint("inboot: LocateProtocol(GOP) status="); eprint_hex(st); eprint("\r\n");
    if (!EFI_ERROR(st) && gop) return gop;

    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS st2 = BS->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL,
                                           &gEfiGraphicsOutputProtocolGuid,
                                           NULL, &count, &handles);
    eprint("inboot: LocateHandleBuffer(GOP) status="); eprint_hex(st2);
    eprint(" handles="); eprint_num(count); eprint("\r\n");
    if (EFI_ERROR(st2) || !handles) return NULL;

    for (UINTN i = 0; i < count && !gop; i++) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *cand = NULL;
        EFI_STATUS st3 = BS->HandleProtocol(handles[i], &gEfiGraphicsOutputProtocolGuid, (void**)&cand);
        eprint("inboot: HandleProtocol(GOP) handle="); eprint_num(i);
        eprint(" status="); eprint_hex(st3); eprint("\r\n");
        if (!EFI_ERROR(st3) && cand) gop = cand;
    }
    BS->FreePool(handles);
    return gop;
}

static void init_framebuffer(boot_info_t *bi) {
    bi->fb.base = 0;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = locate_gop();
    if (!gop) { warn("GOP unavailable, continuing without framebuffer"); return; }
    if (!gop->Mode) { warn("GOP Mode is NULL, continuing without framebuffer"); return; }
    if (!gop->Mode->Info) { warn("GOP Mode->Info is NULL, continuing without framebuffer"); return; }

    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = gop->Mode->Info;
    eprint("inboot: GOP mode="); eprint_num(gop->Mode->Mode);
    eprint(" max="); eprint_num(gop->Mode->MaxMode);
    eprint(" framebuffer base="); eprint_hex(gop->Mode->FrameBufferBase);
    eprint(" size="); eprint_hex(gop->Mode->FrameBufferSize);
    eprint(" resolution="); eprint_num(info->HorizontalResolution);
    eprint("x"); eprint_num(info->VerticalResolution);
    eprint(" ppsl="); eprint_num(info->PixelsPerScanLine);
    eprint(" format="); eprint_num(info->PixelFormat);
    eprint(" ("); eprint(pixel_format_name(info->PixelFormat)); eprint(")\r\n");

    if (!gop->Mode->FrameBufferBase || !gop->Mode->FrameBufferSize ||
        !info->HorizontalResolution || !info->VerticalResolution ||
        info->PixelsPerScanLine < info->HorizontalResolution) {
        warn("GOP reported an unusable framebuffer, continuing without framebuffer");
        return;
    }

    uint32_t red = info->PixelInformation.RedMask;
    uint32_t green = info->PixelInformation.GreenMask;
    uint32_t blue = info->PixelInformation.BlueMask;
    uint32_t fmt;
    if (info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
        fmt = 1; /* BGRX */
        red = 0x00FF0000; green = 0x0000FF00; blue = 0x000000FF;
    } else if (info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
        fmt = 0; /* RGBX */
        red = 0x000000FF; green = 0x0000FF00; blue = 0x00FF0000;
    } else if (info->PixelFormat == PixelBitMask) {
        fmt = (red > blue) ? 1 : 0; /* kernel understands RGBX/BGRX */
    } else {
        warn("GOP pixel format is Blt-only, continuing without framebuffer");
        return;
    }

    bi->fb.base = (uint64_t)gop->Mode->FrameBufferBase;
    bi->fb.size = (uint64_t)gop->Mode->FrameBufferSize;
    bi->fb.width = info->HorizontalResolution;
    bi->fb.height = info->VerticalResolution;
    bi->fb.pixels_per_scanline = info->PixelsPerScanLine;
    bi->fb.bpp = 32;
    bi->fb.pixel_format = fmt;
    uint32_t rsize, rshift, gsize, gshift, bsize, bshift;
    mask_info(red, &rsize, &rshift);
    mask_info(green, &gsize, &gshift);
    mask_info(blue, &bsize, &bshift);
    bi->fb.red_mask_size = rsize;   bi->fb.red_mask_shift = rshift;
    bi->fb.green_mask_size = gsize; bi->fb.green_mask_shift = gshift;
    bi->fb.blue_mask_size = bsize;  bi->fb.blue_mask_shift = bshift;
    eprint("inboot: framebuffer accepted: R="); eprint_hex(red);
    eprint(" G="); eprint_hex(green); eprint(" B="); eprint_hex(blue); eprint("\r\n");
}

static EFI_FILE_PROTOCOL *open_root(void) {
    EFI_LOADED_IMAGE_PROTOCOL *lip = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_STATUS st;

    st = BS->HandleProtocol(gImage, &gEfiLoadedImageProtocolGuid, (void**)&lip);
    if (EFI_ERROR(st) || !lip) fatal("LoadedImageProtocol unavailable");
    st = BS->HandleProtocol(lip->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (void**)&fs);
    if (EFI_ERROR(st) || !fs) fatal("SimpleFileSystem unavailable");
    st = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(st) || !root) fatal("could not open boot volume");
    return root;
}

static void read_file(EFI_FILE_PROTOCOL *root, CHAR16 *name, void **out_buf, UINTN *out_size) {
    EFI_FILE_PROTOCOL *fh = NULL;
    EFI_STATUS st = root->Open(root, &fh, name, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !fh) { eprint("inboot: cannot open "); /*name not printable easily*/ fatal("required file missing"); }

    /* get file info size */
    UINTN info_size = 0;
    fh->GetInfo(fh, &gEfiFileInfoGuid, &info_size, NULL);
    if (info_size == 0) info_size = 512;
    EFI_FILE_INFO *info = NULL;
    st = BS->AllocatePool(EfiLoaderData, info_size, (void**)&info);
    if (EFI_ERROR(st)) fatal("alloc file info failed");
    st = fh->GetInfo(fh, &gEfiFileInfoGuid, &info_size, info);
    if (EFI_ERROR(st)) fatal("GetInfo failed");
    UINTN size = (UINTN)info->FileSize;
    BS->FreePool(info);

    void *buf = NULL;
    st = BS->AllocatePool(EfiLoaderData, size, &buf);
    if (EFI_ERROR(st) || !buf) fatal("alloc file buffer failed");
    st = fh->Read(fh, &size, buf);
    if (EFI_ERROR(st)) fatal("file read failed");
    fh->Close(fh);
    *out_buf = buf;
    *out_size = size;
}

static EFI_PHYSICAL_ADDRESS alloc_pages_at(EFI_PHYSICAL_ADDRESS addr, UINTN pages) {
    EFI_PHYSICAL_ADDRESS a = addr;
    EFI_STATUS st = BS->AllocatePages(AllocateAddress, EfiLoaderData, pages, &a);
    if (EFI_ERROR(st)) {
        eprint("inboot: failed to allocate pages at "); eprint_hex(addr); eprint("\r\n");
        fatal("memory allocation failed");
    }
    return a;
}
/* Allocate below 4 GiB so the kernel's identity/HHDM maps cover it. */
static EFI_PHYSICAL_ADDRESS alloc_pages_below4g(UINTN pages) {
    EFI_PHYSICAL_ADDRESS a = 0xFFFFFFFFULL;
    EFI_STATUS st = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &a);
    if (EFI_ERROR(st)) fatal("memory allocation below 4GiB failed");
    return a;
}

/* ---- paging ---- */
typedef uint64_t pte_t;
#define PTE_P  (1ULL<<0)
#define PTE_W  (1ULL<<1)
#define PTE_PS (1ULL<<7)

static pte_t *new_pt(void) {
    EFI_PHYSICAL_ADDRESS p = alloc_pages_below4g(1);
    memset((void*)(UINTN)p, 0, 4096);
    return (pte_t*)(UINTN)p;
}

static void map_page(pte_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t pml4i = (virt >> 39) & 0x1FF;
    uint64_t pdpi  = (virt >> 30) & 0x1FF;
    uint64_t pdi   = (virt >> 21) & 0x1FF;
    uint64_t pti   = (virt >> 12) & 0x1FF;

    if (!(pml4[pml4i] & PTE_P)) pml4[pml4i] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
    pte_t *pdp = (pte_t*)(UINTN)(pml4[pml4i] & ~0xFFFULL);
    if (!(pdp[pdpi] & PTE_P)) pdp[pdpi] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
    pte_t *pd = (pte_t*)(UINTN)(pdp[pdpi] & ~0xFFFULL);
    if (pd[pdi] & PTE_PS) {
        /* Split an existing 2 MiB large page into 4 KiB entries. */
        uint64_t entry = pd[pdi];
        uint64_t base = entry & ~0x1FFFFFULL;
        uint64_t large_flags = (entry & 0xFFFULL) & ~PTE_PS;
        pte_t *pt = new_pt();
        for (int i = 0; i < 512; i++)
            pt[i] = (base + ((uint64_t)i << 12)) | large_flags | PTE_P;
        pd[pdi] = (uint64_t)(UINTN)pt | PTE_P | PTE_W;
    } else if (!(pd[pdi] & PTE_P)) {
        pd[pdi] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
    }
    pte_t *pt = (pte_t*)(UINTN)(pd[pdi] & ~0xFFFULL);
    pt[pti] = (phys & ~0xFFFULL) | flags | PTE_P;
}

static void map_range(pte_t *pml4, uint64_t virt, uint64_t phys, uint64_t size, uint64_t flags) {
    uint64_t off = 0;
    size = (size + 0xFFF) & ~0xFFFULL;
    for (; off < size; off += 0x1000) {
        map_page(pml4, virt + off, phys + off, flags);
    }
}

/* Find ACPI RSDP */
static uint64_t find_rsdp(void) {
    EFI_GUID *g20 = &gEfiAcpi20TableGuid;
    EFI_GUID *g10 = &gEfiAcpi10TableGuid;
    /* ConfigurationTable is an array of {GUID, VendorTable} */
    typedef struct { EFI_GUID VendorGuid; void *VendorTable; } EFI_CONFIGURATION_TABLE;
    EFI_CONFIGURATION_TABLE *ct = (EFI_CONFIGURATION_TABLE*)ST->ConfigurationTable;
    uint64_t rsdp = 0;
    for (UINTN i = 0; i < ST->NumberOfTableEntries; i++) {
        EFI_GUID *g = &ct[i].VendorGuid;
        int is20 = 1, is10 = 1;
        uint8_t *a=(uint8_t*)g, *b20=(uint8_t*)g20, *b10=(uint8_t*)g10;
        for(int j=0;j<16;j++){ if(a[j]!=b20[j]) is20=0; if(a[j]!=b10[j]) is10=0; }
        if (is20) return (uint64_t)(UINTN)ct[i].VendorTable;
        if (is10) rsdp = (uint64_t)(UINTN)ct[i].VendorTable;
    }
    return rsdp;
}

static inline int guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
    const uint8_t *x=(const uint8_t*)a, *y=(const uint8_t*)b;
    for(int i=0;i<16;i++) if(x[i]!=y[i]) return 0;
    return 1;
}

static uint32_t efi_mem_type_to_inboot(uint32_t t) {
    switch (t) {
        case EfiConventionalMemory: return INBOOT_MEM_USABLE;
        case EfiBootServicesCode:
        case EfiBootServicesData:
        case EfiLoaderCode:
        case EfiLoaderData: return INBOOT_MEM_BOOTLOADER; /* reclaimable after we copy what we need */
        case EfiACPIReclaimMemory: return INBOOT_MEM_ACPI_RECLAIM;
        case EfiACPIMemoryNVS: return INBOOT_MEM_ACPI_NVS;
        default: return INBOOT_MEM_RESERVED;
    }
}

/* ELF loader */
static uint64_t load_elf64(void *elf_buf, UINTN elf_size, uint64_t *out_phys_base, uint64_t *out_size) {
    Elf64_Ehdr *eh = (Elf64_Ehdr*)elf_buf;
    if (elf_size < sizeof(Elf64_Ehdr)) fatal("kernel ELF too small");
    if (*(uint32_t*)eh->e_ident != ELF_MAGIC) fatal("kernel is not a valid ELF");
    if (eh->e_ident[4] != 2) fatal("kernel ELF is not 64-bit");
    if (eh->e_machine != 62) fatal("kernel ELF is not x86_64");

    Elf64_Phdr *ph = (Elf64_Phdr*)((uint8_t*)elf_buf + eh->e_phoff);
    uint64_t min_vaddr = ~0ULL, max_vaddr = 0;
    for (UINT16 i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_vaddr < min_vaddr) min_vaddr = ph[i].p_vaddr;
        uint64_t end = ph[i].p_vaddr + ph[i].p_memsz;
        if (end > max_vaddr) max_vaddr = end;
    }
    if (max_vaddr <= min_vaddr) fatal("kernel ELF has no loadable segments");

    /* We expect higher-half kernel linked at KERNEL_VMA + KERNEL_LMA */
    uint64_t load_base_virt = min_vaddr;
    uint64_t load_base_phys = load_base_virt - 0xFFFFFFFF80000000ULL; /* KERNEL_VMA */
    uint64_t total_size = max_vaddr - min_vaddr;
    UINTN pages = (UINTN)((total_size + 0xFFF) / 0x1000);

    /* Allocate at the required physical address */
    alloc_pages_at((EFI_PHYSICAL_ADDRESS)load_base_phys, pages);
    memset((void*)(UINTN)load_base_phys, 0, pages * 0x1000);

    for (UINT16 i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t dest_phys = ph[i].p_vaddr - 0xFFFFFFFF80000000ULL;
        memcpy((void*)(UINTN)dest_phys, (uint8_t*)elf_buf + ph[i].p_offset, (size_t)ph[i].p_filesz);
        if (ph[i].p_memsz > ph[i].p_filesz) {
            memset((void*)(UINTN)(dest_phys + ph[i].p_filesz), 0, (size_t)(ph[i].p_memsz - ph[i].p_filesz));
        }
    }

    *out_phys_base = load_base_phys;
    *out_size = total_size;
    return eh->e_entry;
}

/* entry point type */
typedef void (*kernel_entry_fn)(boot_info_t *bi);

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    gImage = ImageHandle;
    ST = SystemTable;
    BS = ST->BootServices;

    /* Disable watchdog */
    BS->SetWatchdogTimer(0, 0, 0, NULL);

    /* Open boot volume */
    EFI_FILE_PROTOCOL *root = open_root();

    /* Load kernel and CFS image */
    void *kernel_buf = NULL; UINTN kernel_size = 0;
    void *cfs_buf = NULL; UINTN cfs_size = 0;
    read_file(root, L"kernel.elf", &kernel_buf, &kernel_size);
    read_file(root, L"cfs.img", &cfs_buf, &cfs_size);
    root->Close(root);

    /* Load ELF into memory at its required physical address */
    uint64_t kphys=0, ksize=0;
    uint64_t kentry = load_elf64(kernel_buf, kernel_size, &kphys, &ksize);

    /* Copy CFS image to a stable physical location below 4 GiB. */
    UINTN cfs_pages = (cfs_size + 0xFFF) / 0x1000;
    EFI_PHYSICAL_ADDRESS cfs_phys = alloc_pages_below4g(cfs_pages);
    memcpy((void*)(UINTN)cfs_phys, cfs_buf, cfs_size);

    /* Allocate boot_info below 4 GiB (mapped by kernel HHDM). */
    EFI_PHYSICAL_ADDRESS bi_phys = alloc_pages_below4g((sizeof(boot_info_t) + 0xFFF) / 0x1000);
    boot_info_t *bi = (boot_info_t*)(UINTN)bi_phys;
    memset(bi, 0, sizeof(*bi));
    bi->magic = INBOOT_MAGIC;
    bi->version = INBOOT_VERSION;
    bi->size = sizeof(*bi);
    bi->kernel_phys_base = kphys;
    bi->kernel_virt_base = 0xFFFFFFFF80000000ULL + kphys;
    bi->kernel_size = ksize;
    bi->kernel_entry = kentry;
    bi->initrd_phys = (uint64_t)cfs_phys;
    bi->initrd_size = (uint64_t)cfs_size;
    bi->hhdm_offset = 0xFFFF800000000000ULL;

    /* GOP framebuffer (logs status and falls back to handle enumeration) */
    init_framebuffer(bi);

    /* ACPI */
    bi->acpi.rsdp_phys = find_rsdp();

    /* Build page tables */
    pte_t *pml4 = new_pt();
    /* Identity map first 4 GiB in 2MiB pages for bootloader/runtime transition safety */
    for (uint64_t addr = 0; addr < 0x100000000ULL; addr += 0x200000ULL) {
        /* map 2MiB using large pages: set up PDP/PD with PS */
        uint64_t virt = addr;
        uint64_t pml4i = (virt >> 39) & 0x1FF;
        uint64_t pdpi  = (virt >> 30) & 0x1FF;
        uint64_t pdi   = (virt >> 21) & 0x1FF;
        if (!(pml4[pml4i] & PTE_P)) pml4[pml4i] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
        pte_t *pdp = (pte_t*)(UINTN)(pml4[pml4i] & ~0xFFFULL);
        if (!(pdp[pdpi] & PTE_P)) pdp[pdpi] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
        pte_t *pd = (pte_t*)(UINTN)(pdp[pdpi] & ~0xFFFULL);
        pd[pdi] = (addr & ~0x1FFFFFULL) | PTE_P | PTE_W | PTE_PS;
    }
    /* Higher-half direct map (HHDM) for first 4GiB */
    for (uint64_t addr = 0; addr < 0x100000000ULL; addr += 0x200000ULL) {
        uint64_t virt = bi->hhdm_offset + addr;
        uint64_t pml4i = (virt >> 39) & 0x1FF;
        uint64_t pdpi  = (virt >> 30) & 0x1FF;
        uint64_t pdi   = (virt >> 21) & 0x1FF;
        if (!(pml4[pml4i] & PTE_P)) pml4[pml4i] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
        pte_t *pdp = (pte_t*)(UINTN)(pml4[pml4i] & ~0xFFFULL);
        if (!(pdp[pdpi] & PTE_P)) pdp[pdpi] = (uint64_t)(UINTN)new_pt() | PTE_P | PTE_W;
        pte_t *pd = (pte_t*)(UINTN)(pdp[pdpi] & ~0xFFFULL);
        pd[pdi] = (addr & ~0x1FFFFFULL) | PTE_P | PTE_W | PTE_PS;
    }
    /* Map kernel higher-half (explicit 4K mappings) */
    map_range(pml4, bi->kernel_virt_base, bi->kernel_phys_base, ksize, PTE_W);
    /* Map framebuffer if present (identity + HHDM) */
    if (bi->fb.base && bi->fb.size) {
        uint64_t fb_base = bi->fb.base & ~0xFFFULL;
        uint64_t fb_size = (bi->fb.size + (bi->fb.base - fb_base) + 0xFFF) & ~0xFFFULL;
        map_range(pml4, fb_base, fb_base, fb_size, PTE_W);
        map_range(pml4, bi->hhdm_offset + fb_base, fb_base, fb_size, PTE_W);
    }
    /* Map boot_info and CFS in HHDM (already covered by 4GiB HHDM, but safe) */
    map_range(pml4, bi_phys, bi_phys, sizeof(boot_info_t), PTE_W);
    map_range(pml4, bi->hhdm_offset + bi_phys, bi_phys, sizeof(boot_info_t), PTE_W);

    /* Get memory map and exit boot services */
    UINTN map_size = 0, map_key = 0, desc_size = 0;
    UINT32 desc_ver = 0;
    void *mmap = NULL;
    EFI_STATUS st;
    st = BS->GetMemoryMap(&map_size, NULL, &map_key, &desc_size, &desc_ver);
    /* allocate extra space for entries that may appear */
    map_size += desc_size * 16;
    st = BS->AllocatePool(EfiLoaderData, map_size, &mmap);
    if (EFI_ERROR(st)) fatal("failed to allocate memory map buffer");
    st = BS->GetMemoryMap(&map_size, mmap, &map_key, &desc_size, &desc_ver);
    if (EFI_ERROR(st)) fatal("GetMemoryMap failed");

    st = BS->ExitBootServices(gImage, map_key);
    if (EFI_ERROR(st)) {
        /* The memory map can change between calls: re-query and retry once. */
        BS->FreePool(mmap);
        map_size = 0;
        BS->GetMemoryMap(&map_size, NULL, &map_key, &desc_size, &desc_ver);
        map_size += desc_size * 32;
        mmap = NULL;
        if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, map_size, &mmap)))
            for(;;) __asm__ volatile("hlt");
        if (EFI_ERROR(BS->GetMemoryMap(&map_size, mmap, &map_key, &desc_size, &desc_ver)))
            for(;;) __asm__ volatile("hlt");
        st = BS->ExitBootServices(gImage, map_key);
        if (EFI_ERROR(st)) {
            /* Boot services are unavailable now; halt safely. */
            for(;;) __asm__ volatile("hlt");
        }
    }

    /* Convert UEFI memory map into boot_info mmap */
    bi->mmap_entry_size = sizeof(boot_mmap_entry_t);
    bi->mmap_entry_version = 1;
    bi->mmap_entry_count = 0;
    uint8_t *p = (uint8_t*)mmap;
    for (UINTN off = 0; off + desc_size <= map_size && bi->mmap_entry_count < INBOOT_MAX_MMAP_ENTRIES; off += desc_size) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR*)(p + off);
        boot_mmap_entry_t *e = &bi->mmap[bi->mmap_entry_count++];
        e->phys_start = d->PhysicalStart;
        e->virt_start = 0;
        e->num_pages = d->NumberOfPages;
        e->type = efi_mem_type_to_inboot(d->Type);
        e->attr = (uint32_t)(d->Attribute & 0xFFFFFFFF);
    }

    /* Mark kernel/initrd/boot_info regions explicitly (best-effort override) */
    /* (The kernel PMM will also respect these ranges via boot_info fields.) */

    /* Load CR3 with our page tables */
    __asm__ volatile ("mov %0, %%cr3" : : "r"((uint64_t)(UINTN)pml4) : "memory");

    /* Jump to kernel entry (higher-half) */
    kernel_entry_fn entry = (kernel_entry_fn)(UINTN)bi->kernel_entry;
    /* Pass boot_info as higher-half pointer */
    boot_info_t *bi_hh = (boot_info_t*)(UINTN)(bi->hhdm_offset + (uint64_t)(UINTN)bi_phys);
    entry(bi_hh);

    for(;;) __asm__ volatile("hlt");
    return EFI_SUCCESS;
}
