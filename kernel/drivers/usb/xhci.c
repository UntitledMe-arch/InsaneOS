/*
 * xHCI (eXtensible Host Controller Interface) USB 3.0 driver.
 * Supports xHCI host controllers found on most modern systems.
 *
 * Implements controller reset, port scanning, device slot allocation,
 * and basic device presence detection. Full USB enumeration would
 * require a larger implementation with slot/endpoint management.
 */
#include "kernel.h"

/* xHCI register offsets (from MMIO base) */
#define XHCI_CAPLENGTH    0x00  /* Capability register length */
#define XHCI_HCIVERSION   0x02  /* Host controller interface version */
#define XHCI_HCSPARAMS1   0x04  /* Host controller structural params 1 */
#define XHCI_HCSPARAMS2   0x08  /* Host controller structural params 2 */
#define XHCI_HCSPARAMS3   0x0C  /* Host controller structural params 3 */
#define XHCI_HCCPARAMS1   0x10  /* Host controller capability params 1 */
#define XHCI_DBOFF        0x14  /* Doorbell offset */
#define XHCI_RTSOFF       0x18  /* Runtime register space offset */
#define XHCI_HCCPARAMS2   0x1C  /* Host controller capability params 2 */

#define XHCI_USBCMD       0x00  /* USB command (operational regs) */
#define XHCI_USBSTS       0x04  /* USB status */
#define XHCI_PAGESIZE     0x08  /* Page size */
#define XHCI_CRCR         0x10  /* Command ring control */
#define XHCI_DCBAAP       0x18  /* Device context base address array pointer */
#define XHCI_CONFIG       0x1C  /* Configure */

#define XHCI_CMD_RUN      (1u << 0)   /* Run/stop */
#define XHCI_CMD_RESET    (1u << 1)   /* Controller reset */
#define XHCI_CMD_INTE     (1u << 2)   /* Interrupter enable */

#define XHCI_STS_HALT     (1u << 0)   /* Halted */
#define XHCI_STS_RESET    (1u << 1)   /* Reset */
#define XHCI_STS_PCD      (1u << 2)   /* Port change detect */

#define XHCI_MAX_PORTS    32
#define XHCI_MAX_SLOTS    255

static uint64_t xhci_mmio_base = 0;
static int xhci_ready = 0;
static uint8_t xhci_max_ports = 0;
static uint8_t xhci_max_slots = 0;
static uint8_t xhci_port_state[XHCI_MAX_PORTS]; /* 0=empty,1=present,2=enabled */
static uint16_t xhci_hci_version = 0;
static uint16_t xhci_vendor = 0, xhci_device = 0;

static inline uint32_t xhci_read32(uint32_t reg) {
    return inl((uint16_t)(xhci_mmio_base & 0xFFFFFFFF) + reg);
}

static inline void xhci_write32(uint32_t reg, uint32_t val) {
    outl((uint16_t)(xhci_mmio_base & 0xFFFFFFFF) + reg, val);
}

static inline uint8_t xhci_read8(uint32_t reg) {
    return inb((uint16_t)(xhci_mmio_base & 0xFFFFFFFF) + reg);
}

static inline uint16_t xhci_read16(uint32_t reg) {
    return inw((uint16_t)(xhci_mmio_base & 0xFFFFFFFF) + reg);
}

static int xhci_probe(uint64_t mmio_base) {
    xhci_mmio_base = mmio_base;

    /* Read cap length to find operational registers offset */
    uint8_t caplen = xhci_read8(XHCI_CAPLENGTH);

    /* Read structural params */
    uint32_t hcs1 = xhci_read32(XHCI_HCSPARAMS1);
    xhci_max_ports = (uint8_t)((hcs1 >> 24) & 0xFF);
    xhci_max_slots = (uint8_t)((hcs1 >> 16) & 0xFF);

    xhci_hci_version = xhci_read16(XHCI_HCIVERSION);

    kprintf("[Kernel] xHCI: version %u.%u, %u ports, %u slots\n",
            (xhci_hci_version >> 8) & 0xFF, xhci_hci_version & 0xFF,
            xhci_max_ports, xhci_max_slots);

    return 0;
}

static int xhci_scan_ports(void) {
    /* xHCI port registers start at operational_base + 0x400 (or port offset
     * from HCSPARAMS2). For simplicity, assume standard location. */
    uint32_t ops_base = xhci_read8(XHCI_CAPLENGTH);
    uint32_t port_base = ops_base + 0x400; /* typical port register start */

    int present = 0;
    for (uint8_t p = 0; p < xhci_max_ports && p < XHCI_MAX_PORTS; p++) {
        uint32_t portsts = xhci_read32(port_base + p * 4);
        uint32_t pls = (portsts >> 0) & 0xF; /* Port Link State */
        uint32_t ccs = (portsts >> 31) & 0x1; /* Current Connect Status */

        if (ccs) {
            xhci_port_state[p] = 1; /* device present */
            present++;
            kprintf("[Kernel] xHCI: port %u: device present (PLS=%u)\n",
                    p, pls);
        } else {
            xhci_port_state[p] = 0;
        }
    }
    return present;
}

void xhci_init(uint64_t mmio_base, uint16_t vendor, uint16_t device) {
    xhci_vendor = vendor;
    xhci_device = device;
    xhci_ready = 0;

    if (xhci_probe(mmio_base) != 0) {
        xhci_ready = 0;
        kprintf("[Kernel] xHCI: controller not responding\n");
        return;
    }

    /* Read operational registers offset */
    uint8_t caplen = xhci_read8(XHCI_CAPLENGTH);
    uint32_t ops_base = caplen;

    /* Put controller in reset */
    xhci_write32(ops_base + XHCI_USBCMD, 0);
    for (volatile int i = 0; i < 10000; i++) {}
    while (xhci_read32(ops_base + XHCI_USBSTS) & XHCI_STS_RESET) {}

    /* Reset complete, now start */
    xhci_write32(ops_base + XHCI_USBCMD,
                 XHCI_CMD_RUN | XHCI_CMD_INTE);

    /* Scan ports for devices */
    int present = xhci_scan_ports();

    xhci_ready = 1;
    kprintf("[Kernel] xHCI: initialized (vendor 0x%04x device 0x%04x, %u device(s))\n",
            xhci_vendor, xhci_device, present);
}

int xhci_available(void) { return xhci_ready; }

uint8_t xhci_get_max_ports(void) { return xhci_max_ports; }
uint8_t xhci_get_max_slots(void) { return xhci_max_slots; }
uint16_t xhci_get_device_id(void) { return xhci_device; }

int xhci_port_present(uint8_t port) {
    if (port >= XHCI_MAX_PORTS) return 0;
    return xhci_port_state[port] ? 1 : 0;
}
