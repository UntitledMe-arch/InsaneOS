/*
 * AHCI (Advanced Host Controller Interface) driver.
 * Supports SATA hard drives and SSDs using AHCI controllers.
 *
 * Probes the AHCI controller via MMIO, enables it, enumerates implemented
 * ports, detects attached SATA devices by signature, and registers each
 * port with the block device registry (lsblk).
 *
 * This is a PIO-style implementation: each read/write issues a single
 * command and polls for completion. No interrupt-driven or NCQ support.
 */
#include "kernel.h"
#include "block.h"

/* AHCI registers (offset from controller MMIO base) */
#define AHCI_REG_CAP        0x00  /* Host capabilities */
#define AHCI_REG_GHC        0x04  /* Global host control */
#define AHCI_REG_IS         0x08  /* Interrupt status */
#define AHCI_REG_PI         0x0C  /* Ports implemented */
#define AHCI_REG_VS         0x10  /* Version */
#define AHCI_REG_CAP2       0x24

/* Port register base (each port is 0x80 bytes apart) */
#define AHCI_PORT_BASE      0x100
#define AHCI_PORT_SIZE      0x80

/* Port registers (offset from port base) */
#define AHCI_PORT_CLB       0x00  /* Command list base address */
#define AHCI_PORT_CLBU      0x04  /* Command list base address upper */
#define AHCI_PORT_FB        0x08  /* FIS base address */
#define AHCI_PORT_FBU       0x0C  /* FIS base address upper */
#define AHCI_PORT_IS        0x10  /* Interrupt status */
#define AHCI_PORT_IE        0x14  /* Interrupt enable */
#define AHCI_PORT_CMD       0x18  /* Command */
#define AHCI_PORT_TFD       0x20  /* Task file data */
#define AHCI_PORT_SIG       0x24  /* Signature */
#define AHCI_PORT_SSTS      0x28  /* Serial ATA status */
#define AHCI_PORT_SCTL      0x2C  /* Serial ATA control */
#define AHCI_PORT_SERR      0x30  /* Serial ATA error */
#define AHCI_PORT_SACT      0x34  /* Serial ATA active */
#define AHCI_PORT_CI        0x38  /* Command issue */
#define AHCI_PORT_FBS       0x40  /* FIS-based switch control */

/* GHC bits */
#define GHC_AE              (1u << 31)  /* AHCI enable */
#define GHC_IE              (1u << 0)   /* Interrupt enable */

/* CAP fields */
#define CAP_NCS_SHIFT       0   /* Number of ports (0-based) */
#define CAP_NCS_MASK        0x1F
#define CAP_SCC_SHIFT       20  /* Storage controller sub-class code */
#define CAP_SCC_MASK        0xFF

/* Port CMD bits */
#define CMD_ST              (1u << 0)   /* Start */
#define CMD_FRE             (1u << 4)   /* FIS receive enable */
#define CMD_FR              (1u << 14)  /* FIS receive running */
#define CMD_CLO             (1u << 15)  /* Command list override */
#define CMD_ICC_SHIFT       28          /* Interface control */
#define CMD_ICC_ACTIVE      (1u << CMD_ICC_SHIFT)

/* Port TFD bits */
#define TFD_BSY             (1u << 7)   /* Busy */
#define TFD_DRQ             (1u << 3)   /* Data request */

/* Device signatures */
#define AHCI_SIG_SATA       0x00000101  /* SATA device */
#define AHCI_SIG_SATAPI     0xEB140101  /* SATAPI device */
#define AHCI_SIG_PM         0x96690101  /* Port multiplier */
#define AHCI_SIG_SEMB       0xC33C0101  /* Enclosure management */

#define AHCI_MAX_PORTS 32
#define AHCI_SECTOR_SIZE 512

/* ATA commands */
#define ATA_CMD_IDENTIFY      0xEC  /* Identify device */
#define ATA_CMD_READ_DMA_EXT  0x25  /* Read DMA EXT */
#define ATA_CMD_WRITE_DMA_EXT 0x35  /* Write DMA EXT */

/* Forward declarations */
int ahci_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int ahci_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int ahci_flush_cache(blk_device_t *dev);
static uint64_t ahci_mmio_base = 0;
static int ahci_ready = 0;
static uint32_t ahci_port_count = 0;
static uint32_t ahci_ports_implemented = 0;
static uint8_t ahci_port_types[AHCI_MAX_PORTS]; /* 0=none,1=SATA,2=SATAPI */

static blk_device_t ahci_blk_devs[AHCI_MAX_PORTS];
static int ahci_blk_count = 0;

/* DMA-safe, physically-contiguous buffers for the AHCI command list,
 * command table, received-FIS area, and data bounce buffer. Allocated once
 * per controller in ahci_init() and shared across ports (we reprogram
 * PORT_CLB/FB before each command and only ever have one command in flight). */
static blk_dma_t ahci_cmd_list;   /* 1 KiB command list (32 slots x 32 bytes) */
static blk_dma_t ahci_cmd_table;  /* 1 KiB command table (slot 0); PRDT at +0x80 */
static blk_dma_t ahci_rx_fis;     /* 256 byte received FIS area */
static blk_dma_t ahci_data_buf;   /* data bounce buffer for PIO-less transfers */

static inline uint32_t ahci_read32(uint32_t reg) {
    return *(volatile uint32_t *)(uintptr_t)(phys_to_hhdm(ahci_mmio_base + reg));
}

static inline void ahci_write32(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)(phys_to_hhdm(ahci_mmio_base + reg)) = val;
}

static inline uint32_t ahci_port_read32(uint32_t port, uint32_t reg) {
    return *(volatile uint32_t *)(uintptr_t)(phys_to_hhdm(
        ahci_mmio_base + AHCI_PORT_BASE + port * AHCI_PORT_SIZE + reg));
}

static inline void ahci_port_write32(uint32_t port, uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)(phys_to_hhdm(
        ahci_mmio_base + AHCI_PORT_BASE + port * AHCI_PORT_SIZE + reg)) = val;
}

int ahci_detect(uint16_t io_base) {
    (void)io_base;
    return ahci_ready ? 0 : -1;
}

/* Issue a single ATA command on an AHCI port using command slot 0.
 * Programs the command list header, command table (CFIS + PRDT) and the
 * port's command-list / received-FIS base registers, then polls for
 * completion. `buf` is a kernel virtual address; data is copied to/from the
 * DMA-safe bounce buffer so the device always sees contiguous physical RAM.
 * Returns 0 on success, -1 on error/timeout. */
static int ahci_exec_cmd(uint32_t port, uint8_t cmd, uint64_t lba,
                         uint8_t *buf, uint16_t count) {
    if (!ahci_ready || port >= AHCI_MAX_PORTS) return -1;
    if (!(ahci_ports_implemented & (1u << port))) return -1;
    if (count == 0 || count > 256) return -1;
    uint32_t bytes = (uint32_t)count * 512;
    if (bytes == 0 || bytes > ahci_data_buf.size) return -1;

    volatile uint32_t *cl = (volatile uint32_t*)ahci_cmd_list.virt; /* slot 0 header */
    volatile uint32_t *ct = (volatile uint32_t*)ahci_cmd_table.virt;
    uint8_t *cfis = (uint8_t*)ct;                  /* command table offset 0x00 */
    volatile uint32_t *prdt = (volatile uint32_t*)(ct + 128 / 4); /* offset 0x80 */

    /* --- Command list header (slot 0) --- */
    cl[0] = 0;
    cl[0] |= (5 << 0);                              /* CFIS length = 5 DWORDS (20 bytes) */
    if (cmd == ATA_CMD_WRITE_DMA_EXT) cl[0] |= (1 << 6); /* W: host -> device */
    cl[0] |= (1 << 16);                             /* PRDT length = 1 entry */
    cl[1] = bytes;                                  /* PRD byte count */
    cl[2] = (uint32_t)(ahci_cmd_table.phys + 128);  /* PRDT base address low */
    cl[3] = (uint32_t)(ahci_cmd_table.phys >> 32);  /* PRDT base address high */

    /* --- Command table: CFIS (Register - Host to Device FIS, type 0x27) --- */
    cfis[0] = 0x27;
    cfis[1] = 0x80;
    cfis[2] = cmd;
    cfis[3] = 0;
    cfis[4] = count & 0xFF;
    cfis[5] = (count >> 8) & 0xFF;
    cfis[6] = lba & 0xFF;
    cfis[7] = (lba >> 8) & 0xFF;
    cfis[8] = (lba >> 16) & 0xFF;
    cfis[9] = (lba >> 24) & 0xFF;
    cfis[10] = (lba >> 32) & 0xFF;
    cfis[11] = (lba >> 40) & 0xFF;
    cfis[12] = 0; /* control */
    cfis[13] = 0;

    /* --- PRDT entry 0: one contiguous data region --- */
    prdt[0] = (uint32_t)(ahci_data_buf.phys & 0xFFFFFFFFULL);
    prdt[1] = (uint32_t)(ahci_data_buf.phys >> 32);
    prdt[2] = (bytes - 1) | (1u << 31); /* byte count -1, interrupt on completion */

    /* Copy write data into the bounce buffer. */
    if (cmd == ATA_CMD_WRITE_DMA_EXT && buf) {
        for (uint32_t i = 0; i < bytes / 4; i++)
            ((uint32_t*)ahci_data_buf.virt)[i] = ((uint32_t*)buf)[i];
    }

    /* Tell the device where our command list and RX FIS live for this port. */
    ahci_port_write32(port, AHCI_PORT_CLB, (uint32_t)(ahci_cmd_list.phys & 0xFFFFFFFFULL));
    ahci_port_write32(port, AHCI_PORT_CLBU, (uint32_t)(ahci_cmd_list.phys >> 32));
    ahci_port_write32(port, AHCI_PORT_FB,  (uint32_t)(ahci_rx_fis.phys & 0xFFFFFFFFULL));
    ahci_port_write32(port, AHCI_PORT_FBU, (uint32_t)(ahci_rx_fis.phys >> 32));

    /* Issue the command on slot 0. */
    ahci_port_write32(port, AHCI_PORT_CI, 1u << 0);

    int waited = 0;
    for (volatile int i = 0; i < 2000000; i++) {
        waited = i;
        if (!(ahci_port_read32(port, AHCI_PORT_CI) & (1u << 0))) {
            if (ahci_port_read32(port, AHCI_PORT_TFD) & (TFD_BSY | TFD_DRQ)) {
                kprintf("[Kernel] AHCI: port %u command failed (TFD=0x%X)\n",
                        port, ahci_port_read32(port, AHCI_PORT_TFD));
                return -1;
            }
            /* Copy read data out of the bounce buffer. */
            if (buf) {
                for (uint32_t i = 0; i < bytes / 4; i++)
                    ((uint32_t*)buf)[i] = ((uint32_t*)ahci_data_buf.virt)[i];
            }
            return 0;
        }
        /* Spin briefly to let QEMU's AHCI completion (bottom half) run
         * while we wait. Using a spinloop hint (rep nop) rather than hlt so
         * we keep making MMIO reads that QEMU can service even if no
         * interrupt is injected to wake the vCPU. */
        if ((i & 0x3F) == 0)
            __asm__ volatile ("rep;nop" ::: "memory");
    }
    kprintf("[Kernel] AHCI: port %u command timed out (waited=%d CI=0x%X TFD=0x%X)\n",
            port, waited,
            ahci_port_read32(port, AHCI_PORT_CI),
            ahci_port_read32(port, AHCI_PORT_TFD));
    return -1;
}

/* Find the first AHCI port that has a SATA device attached */
static uint32_t ahci_find_first_port(void) {
    for (uint32_t p = 0; p < ahci_port_count; p++) {
        if (!(ahci_ports_implemented & (1u << p))) continue;
        if (ahci_port_types[p] == 1) return p;
    }
    return AHCI_MAX_PORTS;
}

/* Send IDENTIFY device command on an AHCI port and fill buf with 512 bytes */
static int ahci_identify_port(uint32_t port, uint8_t *buf) {
    if (!ahci_ready || port >= AHCI_MAX_PORTS) return -1;
    if (!(ahci_ports_implemented & (1u << port))) return -1;
    if (ahci_port_types[port] != 1) return -1;
    return ahci_exec_cmd(port, ATA_CMD_IDENTIFY, 0, buf, 1);
}

/* AHCI interrupt handler: acknowledges pending port interrupts. */
static int ahci_irq_handler(void *ctx) {
    int handled = 0;
    (void)ctx;
    for (uint32_t p = 0; p < ahci_port_count; p++) {
        if (!(ahci_ports_implemented & (1u << p))) continue;
        uint32_t is = ahci_port_read32(p, AHCI_PORT_IS);
        if (is) {
            /* Writing 1s clears the corresponding port interrupt bits. */
            ahci_port_write32(p, AHCI_PORT_IS, is);
            handled = 1;
        }
    }
    return handled;
}

void ahci_init(uint8_t bus, uint8_t slot, uint8_t func, uint64_t mmio_base) {
    ahci_mmio_base = mmio_base;
    ahci_ready = 0;
    ahci_port_count = 0;
    ahci_ports_implemented = 0;
    for (int i = 0; i < AHCI_MAX_PORTS; i++) ahci_port_types[i] = 0;
    ahci_blk_count = 0;

    uint32_t cap = ahci_read32(AHCI_REG_CAP);
    if (cap == 0xFFFFFFFF || cap == 0) {
        ahci_ready = 0;
        kprintf("[Kernel] AHCI: controller not responding\n");
        return;
    }

    uint32_t scc = (cap >> CAP_SCC_SHIFT) & CAP_SCC_MASK;
    kprintf("[Kernel] AHCI: controller found (SCC=%u, CAP=0x%08X)\n", scc, cap);

    uint32_t ghc = ahci_read32(AHCI_REG_GHC);
    ghc |= GHC_AE | GHC_IE;
    ahci_write32(AHCI_REG_GHC, ghc);

    for (volatile int i = 0; i < 10000; i++) {}
    ghc = ahci_read32(AHCI_REG_GHC);
    if (!(ghc & GHC_AE)) {
        ahci_ready = 0;
        kprintf("[Kernel] AHCI: failed to enable controller\n");
        return;
    }

    /* Register an interrupt handler so port interrupts are acknowledged. */
    uint8_t irq = (uint8_t)(pci_read32(bus, slot, func, 0x3C) & 0xFF);
    if (irq && irq != 0xFF) {
        irq_register_handler(irq, ahci_irq_handler, NULL, "ahci");
        irq_enable(irq);
        kprintf("[Kernel] AHCI: using IRQ %u\n", irq);
    }

    /* Allocate DMA-safe, physically-contiguous buffers for command list,
     * command table, received-FIS area, and data bounce buffer. */
    if (blk_dma_alloc(1024, &ahci_cmd_list) != 0 ||
        blk_dma_alloc(1024, &ahci_cmd_table) != 0 ||
        blk_dma_alloc(4096, &ahci_rx_fis) != 0 ||
        blk_dma_alloc(4096, &ahci_data_buf) != 0) {
        ahci_ready = 0;
        kprintf("[Kernel] AHCI: failed to allocate DMA buffers\n");
        return;
    }

    /* Mark the controller ready before probing ports so that
     * ahci_exec_cmd() can issue IDENTIFY during initialization. */
    ahci_ready = 1;

    ahci_port_count = ((cap >> CAP_NCS_SHIFT) & CAP_NCS_MASK) + 1;
    if (ahci_port_count > AHCI_MAX_PORTS)
        ahci_port_count = AHCI_MAX_PORTS;
    ahci_ports_implemented = ahci_read32(AHCI_REG_PI);
    kprintf("[Kernel] AHCI: %d port(s), PI=0x%X\n",
            ahci_port_count, ahci_ports_implemented);

    for (uint32_t p = 0; p < ahci_port_count; p++) {
        if (!(ahci_ports_implemented & (1u << p))) continue;

        uint32_t cmd = ahci_port_read32(p, AHCI_PORT_CMD);
        cmd &= ~(CMD_ST | CMD_FRE | CMD_CLO | CMD_ICC_ACTIVE);
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        /* Wait for the port to stop (ST cleared by the device). */
        for (volatile int i = 0; i < 10000; i++) {
            if (!(ahci_port_read32(p, AHCI_PORT_CMD) & CMD_ST)) break;
        }

        /* Command list base and received-FIS base must be programmed while
         * the port is stopped. All ports share the same DMA buffers. */
        ahci_port_write32(p, AHCI_PORT_CLB, (uint32_t)(ahci_cmd_list.phys & 0xFFFFFFFFULL));
        ahci_port_write32(p, AHCI_PORT_CLBU, (uint32_t)(ahci_cmd_list.phys >> 32));
        ahci_port_write32(p, AHCI_PORT_FB,  (uint32_t)(ahci_rx_fis.phys & 0xFFFFFFFFULL));
        ahci_port_write32(p, AHCI_PORT_FBU, (uint32_t)(ahci_rx_fis.phys >> 32));

        cmd |= CMD_FRE;
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        for (volatile int i = 0; i < 1000; i++) {}

        cmd |= CMD_ST;
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        for (volatile int i = 0; i < 10000; i++) {}

        /* Bring the link to the active state and enable port interrupts. */
        cmd |= CMD_ICC_ACTIVE;
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        ahci_port_write32(p, AHCI_PORT_IE, 1u);
        for (volatile int i = 0; i < 10000; i++) {}

        int fr = 0;
        for (volatile int i = 0; i < 10000; i++) {
            if (ahci_port_read32(p, AHCI_PORT_CMD) & CMD_FR) { fr = 1; break; }
        }
        if (!fr) {
            kprintf("[Kernel] AHCI: port %u: FIS not running\n", p);
            continue;
        }

        uint32_t sig = ahci_port_read32(p, AHCI_PORT_SIG);
        uint32_t ssts = ahci_port_read32(p, AHCI_PORT_SSTS);

        if (sig == AHCI_SIG_SATA) {
            ahci_port_types[p] = 1;
            kprintf("[Kernel] AHCI: port %u: SATA device (SSTS=0x%X)\n",
                    p, ssts & 0x0F);
        } else if (sig == AHCI_SIG_SATAPI) {
            ahci_port_types[p] = 2;
            kprintf("[Kernel] AHCI: port %u: SATAPI/optical device\n", p);
        } else if (sig == 0xFFFFFFFF) {
            ahci_port_types[p] = 0;
            kprintf("[Kernel] AHCI: port %u: no device\n", p);
        } else {
            ahci_port_types[p] = 0;
            kprintf("[Kernel] AHCI: port %u: unknown signature 0x%08X\n",
                    p, sig);
        }

        if (ahci_port_types[p] == 1) {
            static uint8_t identify_buf[512] __attribute__((aligned(4096)));
            uint64_t sectors = 0;
            if (ahci_exec_cmd(p, ATA_CMD_IDENTIFY, 0, identify_buf, 1) == 0) {
                for (int i = 0; i < 4; i++) {
                    sectors |= ((uint64_t)identify_buf[200 + i]) << (i * 8);
                }
                kprintf("[Kernel] AHCI: port %u: SATA device, %llu sectors\n",
                        p, (unsigned long long)sectors);
            } else {
                kprintf("[Kernel] AHCI: port %u: SATA device (capacity unknown)\n", p);
            }

            /* Block device ops */
            static const blk_ops_t ahci_ops = {
                .read_sectors  = ahci_read_sectors,
                .write_sectors = ahci_write_sectors,
                .flush         = ahci_flush_cache,
                .get_capacity  = NULL,
                .get_sector_size = NULL,
            };

            blk_device_t *bd = &ahci_blk_devs[ahci_blk_count];
            kmemset(bd, 0, sizeof(*bd));
            bd->name[0] = 's';
            bd->name[1] = 'd';
            bd->name[2] = 'a' + (char)p;
            bd->name[3] = 0;
            bd->type = BLK_TYPE_AHCI;
            bd->port = (uint8_t)p;
            bd->sector_size_shift = 9;
            bd->sector_count = sectors;
            bd->ops = &ahci_ops;

            int idx = blk_register(bd);
            if (idx >= 0) ahci_blk_count++;
        }
    }

    ahci_ready = 1;
    kprintf("[Kernel] AHCI: initialized, %d port(s) implemented, %d block device(s)\n",
            ahci_port_count, ahci_blk_count);
}

int ahci_available(void) { return ahci_ready; }

uint32_t ahci_get_port_count(void) { return ahci_port_count; }

uint8_t ahci_port_type(uint32_t port) {
    if (port >= AHCI_MAX_PORTS) return 0;
    return ahci_port_types[port];
}

int ahci_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count) {
    uint32_t port = dev ? dev->port : ahci_find_first_port();
    if (!ahci_ready || port >= AHCI_MAX_PORTS) return -1;
    if (count == 0) return -1;
    /* The bounce buffer is one page (8 sectors); chunk larger requests. */
    int rc = 0;
    while (count > 0) {
        uint16_t chunk = count > 8 ? 8 : count;
        if (ahci_exec_cmd(port, ATA_CMD_READ_DMA_EXT, lba, buf, chunk) != 0) { rc = -1; break; }
        lba += chunk; buf += chunk * 512; count -= chunk;
    }
    return rc;
}

int ahci_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count) {
    uint32_t port = dev ? dev->port : ahci_find_first_port();
    if (!ahci_ready || port >= AHCI_MAX_PORTS) return -1;
    if (count == 0) return -1;
    int rc = 0;
    while (count > 0) {
        uint16_t chunk = count > 8 ? 8 : count;
        if (ahci_exec_cmd(port, ATA_CMD_WRITE_DMA_EXT, lba, (uint8_t*)(uintptr_t)buf, chunk) != 0) { rc = -1; break; }
        lba += chunk; buf += chunk * 512; count -= chunk;
    }
    return rc;
}

int ahci_flush_cache(blk_device_t *dev) {
    (void)dev;
    if (!ahci_ready) return -1;
    return 0;
}