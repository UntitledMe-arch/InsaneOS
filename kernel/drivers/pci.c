#include "kernel.h"

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t addr = (uint32_t)(1u<<31) | ((uint32_t)bus<<16) | ((uint32_t)slot<<11) |
                    ((uint32_t)func<<8) | (offset & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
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

void nvme_detect(void) {
    int found = 0;
    for (int i = 0; i < device_count; i++) {
        if (devices[i].classc == 0x01 && devices[i].subclass == 0x08) {
            /* NVMe controller */
            found = 1;
            kprintf("[Kernel] NVMe controller detected (bus %u slot %u func %u vendor %x device %x)\n",
                devices[i].bus, devices[i].slot, devices[i].func, devices[i].vendor, devices[i].device);
        }
    }
    if (!found) {
        kprintf("[Kernel] NVMe: no controller detected\n");
    }
}
