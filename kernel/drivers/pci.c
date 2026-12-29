#include "kernel.h"

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t addr = (uint32_t)(1u<<31) | ((uint32_t)bus<<16) | ((uint32_t)slot<<11) |
                    ((uint32_t)func<<8) | (offset & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    uint32_t addr = (uint32_t)(1u<<31) | ((uint32_t)bus<<16) | ((uint32_t)slot<<11) |
                    ((uint32_t)func<<8) | (offset & 0xFC);
    outl(0xCF8, addr);
    outl(0xCFC, val);
}
static uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t v = pci_read32(bus, slot, func, offset);
    return (uint16_t)((v >> ((offset & 2) * 8)) & 0xFFFF);
}

typedef struct { uint8_t bus,slot,func; uint16_t vendor,device; uint8_t classc,subclass,prog; } pci_dev_t;
static pci_dev_t devices[64];
static int device_count = 0;

void pci_init(void) {
    device_count = 0;
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint16_t vendor = pci_read16(bus, slot, func, 0);
                if (vendor == 0xFFFF) { if (func == 0) break; continue; }
                uint16_t device = pci_read16(bus, slot, func, 2);
                uint32_t cd = pci_read32(bus, slot, func, 8);
                uint8_t classc = (cd >> 24) & 0xFF;
                uint8_t subclass = (cd >> 16) & 0xFF;
                uint8_t prog = (cd >> 8) & 0xFF;
                if (device_count < 64) {
                    devices[device_count++] = (pci_dev_t){(uint8_t)bus,slot,func,vendor,device,classc,subclass,prog};
                }
                /* if not multifunction, skip funcs */
                if (func == 0) {
                    uint8_t header = (pci_read16(bus, slot, func, 0x0E) & 0xFF);
                    if (!(header & 0x80)) break;
                }
            }
        }
    }
    kprintf("[Kernel] PCI: %d device(s) found\n", device_count);
}

int pci_list(sys_pciinfo_t *out, int max) {
    int n = 0;
    for (int i = 0; i < device_count && n < max; i++, n++) {
        out[n].vendor = devices[i].vendor;
        out[n].device = devices[i].device;
        out[n].bus = devices[i].bus;
        out[n].slot = devices[i].slot;
        out[n].func = devices[i].func;
        out[n].classc = devices[i].classc;
        out[n].subclass = devices[i].subclass;
        out[n].prog = devices[i].prog;
    }
    return n;
}

/* Find the first NVMe controller (class 0x01 subclass 0x08). Prefers
 * NVM Express prog IF 0x02, but accepts any prog IF as a fallback.
 * Returns 1 and fills non-NULL outputs when a usable MMIO BAR0 is found.
 * Returns 0 if no controller or BAR0 is absent, all-ones, or an I/O BAR. */
int pci_find_nvme(uint8_t *bus, uint8_t *slot, uint8_t *func, uint64_t *bar0) {
    int best = -1;
    int fallback = -1;

    for (int i = 0; i < device_count; i++) {
        if (devices[i].classc != 0x01 || devices[i].subclass != 0x08)
            continue;
        if (devices[i].prog == 0x02) {
            best = i;
            break;
        }
        if (fallback < 0)
            fallback = i;
    }

    int idx = (best >= 0) ? best : fallback;
    if (idx < 0)
        return 0;

    const pci_dev_t *dev = &devices[idx];
    uint32_t raw = pci_read32(dev->bus, dev->slot, dev->func, 0x10);
    if (raw == 0 || raw == 0xFFFFFFFFu || (raw & 1u))
        return 0;

    uint64_t base = pci_read_bar(dev->bus, dev->slot, dev->func, 0);
    if (base == 0 || base == 0xFFFFFFFFu)
        return 0;

    if (bus)  *bus  = dev->bus;
    if (slot) *slot = dev->slot;
    if (func) *func = dev->func;
    if (bar0) *bar0 = base;
    return 1;
}

/* Enable memory-space and bus-master DMA in the PCI command register.
 * Upper 16 status bits are written as zero (RW1C, clears any pending status). */
void pci_enable_bus_master(uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t cmd = pci_read32(bus, slot, func, 0x04);
    uint32_t value = (cmd & 0x0000FFFFu) | 0x0006u;
    pci_write32(bus, slot, func, 0x04, value);
}

void nvme_detect(void) {
    uint8_t bus = 0, slot = 0, func = 0;
    uint64_t bar0 = 0;
    if (pci_find_nvme(&bus, &slot, &func, &bar0)) {
        kprintf("[Kernel] NVMe controller detected (bus %u slot %u func %u BAR0=0x%lX)\n",
                bus, slot, func, (unsigned long)bar0);
    } else {
        kprintf("[Kernel] NVMe: no controller detected\n");
    }
}

/* Find the first PCI device matching class/subclass/prog.
 * Returns 1 if found, 0 if not. Fills out parameters with device info. */
int pci_find_by_class(uint8_t classc, uint8_t subclass, uint8_t prog,
                      uint8_t *bus, uint8_t *slot, uint8_t *func,
                      uint16_t *vendor, uint16_t *device) {
    for (int i = 0; i < device_count; i++) {
        if (devices[i].classc == classc &&
            devices[i].subclass == subclass &&
            (prog == 0xFF || devices[i].prog == prog)) {
            if (bus)   *bus   = devices[i].bus;
            if (slot)  *slot  = devices[i].slot;
            if (func)  *func  = devices[i].func;
            if (vendor) *vendor = devices[i].vendor;
            if (device) *device = devices[i].device;
            return 1;
        }
    }
    return 0;
}

/* Read a PCI Base Address Register (BAR) and return the decoded base address.
 * For MMIO BARs the result is the MMIO base; for I/O BARs it is the I/O port.
 * Returns 0 on failure (e.g. BAR not implemented). */
uint64_t pci_read_bar(uint8_t bus, uint8_t slot, uint8_t func, int bar_index) {
    if (bar_index < 0 || bar_index > 5)
        return 0;
    uint8_t offset = 0x10 + bar_index * 4;
    uint32_t bar = pci_read32(bus, slot, func, offset);

    /* Check if BAR is implemented */
    if (bar == 0 || bar == 0xFFFFFFFF)
        return 0;

    if (bar & 0x1) {
        /* I/O space BAR */
        return (uint64_t)(bar & ~0x3u);
    } else {
        /* MMIO space BAR */
        uint64_t base = (uint64_t)(bar & ~0xFu);
        uint8_t type = (bar >> 1) & 0x3;
        if (type == 2 && bar_index < 5) {
            uint32_t bar_hi = pci_read32(bus, slot, func, offset + 4);
            base |= ((uint64_t)bar_hi) << 32;
        }
        return base;
    }
}

/* Find the first PCI device matching vendor ID.
 * Returns 1 if found, 0 if not. */
int pci_find_by_vendor(uint16_t vendor,
                       uint8_t *bus, uint8_t *slot, uint8_t *func,
                       uint16_t *device) {
    for (int i = 0; i < device_count; i++) {
        if (devices[i].vendor == vendor) {
            if (bus)   *bus   = devices[i].bus;
            if (slot)  *slot  = devices[i].slot;
            if (func)  *func  = devices[i].func;
            if (device) *device = devices[i].device;
            return 1;
        }
    }
    return 0;
}

/* Callback type for PCI BAR iteration. */
typedef int (*pci_bar_cb_t)(uint8_t bus, uint8_t slot, uint8_t func,
                            uint64_t bar, uint16_t vendor, uint16_t device,
                            void *ctx);

/* Iterate over all PCI devices matching class/subclass/prog.
 * For each match, call cb with every valid BAR.
 * Returns non-zero to stop iteration early. */
void pci_for_each_bar(uint8_t classc, uint8_t subclass, uint8_t prog,
                      pci_bar_cb_t cb, void *ctx) {
    for (int i = 0; i < device_count; i++) {
        if ((classc == 0xFF || devices[i].classc == classc) &&
            (subclass == 0xFF || devices[i].subclass == subclass) &&
            (prog == 0xFF || devices[i].prog == prog)) {
            /* Scan BARs from 5 down to 0: MMIO BARs are typically at higher
             * indices, and I/O BARs at lower indices. We want MMIO first. */
            for (int b = 5; b >= 0; b--) {
                uint64_t bar = pci_read_bar(devices[i].bus,
                                            devices[i].slot,
                                            devices[i].func, b);
                if (bar && bar != 0xFFFFFFFF) {
                    kprintf("[Kernel] PCI: bus=%u slot=%u func=%u BAR%d=0x%lX\n",
                            devices[i].bus, devices[i].slot, devices[i].func,
                            b, (unsigned long)bar);
                    int stop = cb(devices[i].bus, devices[i].slot,
                                  devices[i].func, bar,
                                  devices[i].vendor, devices[i].device,
                                  ctx);
                    if (stop)
                        return;
                }
            }
        }
    }
}

/* Iterate over all PCI devices matching vendor ID. */
void pci_for_each_vendor(uint16_t vendor,
                         pci_bar_cb_t cb, void *ctx) {
    for (int i = 0; i < device_count; i++) {
        if (devices[i].vendor == vendor) {
            for (int b = 0; b < 6; b++) {
                uint64_t bar = pci_read_bar(devices[i].bus,
                                            devices[i].slot,
                                            devices[i].func, b);
                if (bar && bar != 0xFFFFFFFF) {
                    int stop = cb(devices[i].bus, devices[i].slot,
                                  devices[i].func, bar,
                                  devices[i].vendor, devices[i].device,
                                  ctx);
                    if (stop)
                        return;
                }
            }
        }
    }
}
