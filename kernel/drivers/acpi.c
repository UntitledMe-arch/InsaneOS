#include "kernel.h"

typedef struct {
    char signature[8];
    uint8_t checksum;
    char oem[6];
    uint8_t revision;
    uint32_t rsdt_addr;
    uint32_t length;
    uint64_t xsdt_addr;
    uint8_t ext_checksum;
    uint8_t reserved[3];
} __attribute__((packed)) rsdp_t;

typedef struct {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem[6];
    char oem_table[8];
    uint32_t oem_rev;
    uint32_t creator_id;
    uint32_t creator_rev;
} __attribute__((packed)) acpi_sdt_hdr_t;

static int acpi_checksum(void *p, size_t len) {
    uint8_t sum = 0;
    uint8_t *b = (uint8_t*)p;
    for (size_t i = 0; i < len; i++) sum += b[i];
    return sum == 0;
}

void acpi_init(uint64_t rsdp_phys) {
    if (!rsdp_phys) {
        kprintf("[Kernel] ACPI: RSDP not found\n");
        return;
    }
    rsdp_t *rsdp = (rsdp_t*)phys_to_hhdm(rsdp_phys);
    if (kmemcmp(rsdp->signature, "RSD PTR ", 8) != 0) {
        kprintf("[Kernel] ACPI: invalid RSDP signature\n");
        return;
    }
    if (!acpi_checksum(rsdp, 20)) {
        kprintf("[Kernel] ACPI: RSDP checksum invalid\n");
        return;
    }
    char oem[7] = {0};
    kmemcpy(oem, rsdp->oem, 6);
    kprintf("[Kernel] ACPI: RSDP found (rev %u, OEM %s)\n", rsdp->revision, oem);

    uint64_t sdt_phys = 0;
    int use_xsdt = 0;
    if (rsdp->revision >= 2 && rsdp->xsdt_addr) {
        sdt_phys = rsdp->xsdt_addr;
        use_xsdt = 1;
    } else {
        sdt_phys = rsdp->rsdt_addr;
    }
    acpi_sdt_hdr_t *sdt = (acpi_sdt_hdr_t*)phys_to_hhdm(sdt_phys);
    if (!acpi_checksum(sdt, sdt->length)) {
        kprintf("[Kernel] ACPI: root SDT checksum invalid\n");
        return;
    }
    uint32_t entries = (sdt->length - sizeof(acpi_sdt_hdr_t)) / (use_xsdt ? 8 : 4);
    kprintf("[Kernel] ACPI: %s with %u entries\n", use_xsdt ? "XSDT" : "RSDT", entries);

    uint8_t *ptr = (uint8_t*)sdt + sizeof(acpi_sdt_hdr_t);
    for (uint32_t i = 0; i < entries; i++) {
        uint64_t entry_phys = use_xsdt ? ((uint64_t*)ptr)[i] : ((uint32_t*)ptr)[i];
        acpi_sdt_hdr_t *hdr = (acpi_sdt_hdr_t*)phys_to_hhdm(entry_phys);
        char sig[5]; kmemcpy(sig, hdr->signature, 4); sig[4]=0;
        kprintf("[Kernel] ACPI: table %s (%u bytes)\n", sig, hdr->length);
    }
}
