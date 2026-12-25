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

static uint64_t ahci_mmio_base = 0;
static int ahci_ready = 0;
static uint32_t ahci_port_count = 0;
static uint32_t ahci_ports_implemented = 0;
static uint8_t ahci_port_types[AHCI_MAX_PORTS]; /* 0=none,1=SATA,2=SATAPI */

static blk_device_t ahci_blk_devs[AHCI_MAX_PORTS];
static int ahci_blk_count = 0;

/* Forward declarations */
int ahci_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count);
int ahci_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count);
int ahci_flush_cache(void);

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

static int ahci_port_wait_clear(uint32_t port, uint32_t reg, uint32_t bit,
                                uint32_t timeout_us) {
    for (volatile uint32_t i = 0; i < timeout_us * 100; i++) {
        if (!(ahci_port_read32(port, reg) & bit))
            return 0;
    }
    return -1;
}

static void ahci_probe_ports(void) {
    uint32_t cap = ahci_read32(AHCI_REG_CAP);
    ahci_port_count = ((cap >> CAP_NCS_SHIFT) & CAP_NCS_MASK) + 1;
    if (ahci_port_count > AHCI_MAX_PORTS)
        ahci_port_count = AHCI_MAX_PORTS;

    ahci_ports_implemented = ahci_read32(AHCI_REG_PI);

    kprintf("[Kernel] AHCI: %d port(s), PI=0x%X\n",
            ahci_port_count, ahci_ports_implemented);

    for (uint32_t p = 0; p < ahci_port_count; p++) {
        if (!(ahci_ports_implemented & (1u << p))) {
            ahci_port_types[p] = 0;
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
    }
}

int ahci_detect(uint16_t io_base) {
    (void)io_base;
    return ahci_ready ? 0 : -1;
}

void ahci_init(uint64_t mmio_base) {
    ahci_mmio_base = mmio_base;
    ahci_ready = 0;
    ahci_port_count = 0;
    ahci_ports_implemented = 0;
    for (int i = 0; i < AHCI_MAX_PORTS; i++) ahci_port_types[i] = 0;
    ahci_blk_count = 0;

    /* Check if controller responds */
    uint32_t cap = ahci_read32(AHCI_REG_CAP);
    if (cap == 0xFFFFFFFF || cap == 0) {
        ahci_ready = 0;
        kprintf("[Kernel] AHCI: controller not responding\n");
        return;
    }

    uint32_t scc = (cap >> CAP_SCC_SHIFT) & CAP_SCC_MASK;
    kprintf("[Kernel] AHCI: controller found (SCC=%u, CAP=0x%08X)\n", scc, cap);

    /* Enable AHCI controller */
    uint32_t ghc = ahci_read32(AHCI_REG_GHC);
    ghc |= GHC_AE | GHC_IE;
    ahci_write32(AHCI_REG_GHC, ghc);

    /* Wait for AE to take effect */
    for (volatile int i = 0; i < 10000; i++) {}
    ghc = ahci_read32(AHCI_REG_GHC);
    if (!(ghc & GHC_AE)) {
        ahci_ready = 0;
        kprintf("[Kernel] AHCI: failed to enable controller\n");
        return;
    }

    /* Start each implemented port and probe for devices */
    for (uint32_t p = 0; p < ahci_port_count; p++) {
        if (!(ahci_ports_implemented & (1u << p))) continue;

        uint32_t cmd = ahci_port_read32(p, AHCI_PORT_CMD);
        /* Stop port first */
        cmd &= ~(CMD_ST | CMD_FRE | CMD_CLO | CMD_ICC_ACTIVE);
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        for (volatile int i = 0; i < 1000; i++) {}

        /* Enable FIS receive */
        cmd |= CMD_FRE;
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        for (volatile int i = 0; i < 1000; i++) {}

        /* Start port */
        cmd |= CMD_ST;
        ahci_port_write32(p, AHCI_PORT_CMD, cmd);
        for (volatile int i = 0; i < 10000; i++) {}

        /* Wait for FR (FIS Receive Running) */
        int fr = 0;
        for (volatile int i = 0; i < 10000; i++) {
            if (ahci_port_read32(p, AHCI_PORT_CMD) & CMD_FR) { fr = 1; break; }
        }
        if (!fr) {
            kprintf("[Kernel] AHCI: port %u: FIS not running\n", p);
            continue;
        }

        /* Now probe device signature */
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

        /* Register this port as a block device if it has a SATA device */
        if (ahci_port_types[p] == 1) {
            blk_device_t *bd = &ahci_blk_devs[ahci_blk_count];
            kmemset(bd, 0, sizeof(*bd));
            bd->name[0] = 's';
            bd->name[1] = 'd';
            bd->name[2] = 'a' + (char)p;
            bd->name[3] = 0;
            bd->type = BLK_TYPE_AHCI;
            bd->port = (uint8_t)p;
            bd->sector_size_shift = 9; /* 512 bytes */
            bd->sector_count = 0; /* capacity unknown without IDENTIFY */

            bd->read_sectors = (int (*)(uint64_t, uint8_t*, uint16_t))ahci_read_sectors;
            bd->write_sectors = (int (*)(uint64_t, const uint8_t*, uint16_t))ahci_write_sectors;
            bd->flush = (int (*)(void))ahci_flush_cache;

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

/* Start an AHCI port and probe for attached devices. */
static void ahci_start_port(uint32_t p) {
    uint32_t cmd = ahci_port_read32(p, AHCI_PORT_CMD);

    /* Stop port first */
    cmd &= ~(CMD_ST | CMD_FRE | CMD_CLO | CMD_ICC_ACTIVE);
    ahci_port_write32(p, AHCI_PORT_CMD, cmd);
    for (volatile int i = 0; i < 1000; i++) {}

    /* Enable FIS receive */
    cmd |= CMD_FRE;
    ahci_port_write32(p, AHCI_PORT_CMD, cmd);
    for (volatile int i = 0; i < 1000; i++) {}

    /* Start port */
    cmd |= CMD_ST;
    ahci_port_write32(p, AHCI_PORT_CMD, cmd);
    for (volatile int i = 0; i < 10000; i++) {}

    /* Wait for FR (FIS Receive Running) */
    for (volatile int i = 0; i < 10000; i++) {
        if (ahci_port_read32(p, AHCI_PORT_CMD) & CMD_FR)
            break;
    }

    /* Now probe device signature */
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
}

/* Issue a READ DMA EXT command on an AHCI port using a command slot.
 * Uses a simple command list built in a fixed DMA buffer.
 */
static int ahci_exec_cmd(uint32_t port, int write, uint64_t lba,
                         uint8_t *buf, uint16_t count) {
    /* We need DMA-able memory for the command list, command table, and
     * data buffer. For now, use a fixed page below 4 GiB that is
     * identity-mapped. */
    static uint8_t cmd_mem[4096] __attribute__((aligned(4096)));
    static uint8_t data_buf[4096 * 256] __attribute__((aligned(4096)));

    /* Command list base: offset 0 */
    /* Command table: offset 1024 */
    /* PRDT: offset 2048 */
    volatile uint32_t *cl = (volatile uint32_t*)(cmd_mem + 0);
    volatile uint32_t *ct = (volatile uint32_t*)(cmd_mem + 1024);
    volatile uint32_t *prdt = (volatile uint32_t*)(cmd_mem + 2048);

    /* Build command header */
    cl[0] = 0; /* DWORD 0: flags, PRDT length */
    cl[0] |= (8 << 16); /* PRDT entries = 1 (8 bytes per PRDT) */
    if (write) cl[0] |= (1 << 10); /* C: write */
    cl[1] = 0; /* DWORD 1: command table base low */
    cl[2] = 0; /* DWORD 2: command table base high */

    /* Build command table */
    /* DWORD 0: command FIS (32 bytes) */
    ct[0] = 0x27; /* FIS type = Register - Host to Device */
    ct[1] = 0; /* DWORD 1 */
    ct[2] = 0; /* DWORD 2 */
    ct[3] = 0; /* DWORD 3 */
    ct[4] = 0; /* DWORD 4 */
    ct[5] = 0; /* DWORD 5 */
    ct[6] = 0; /* DWORD 6 */
    ct[7] = 0; /* DWORD 7 */

    /* Command FIS: offset 0 within command table */
    uint8_t *cfis = (uint8_t*)(cmd_mem + 1024);
    cfis[0] = 0x27; /* Register - Host to Device FIS */
    cfis[1] = 0x80; /* Command */
    cfis[2] = write ? 0x35 : 0x25; /* WRITE DMA EXT / READ DMA EXT */
    cfis[3] = 0; /* Control */
    cfis[4] = count & 0xFF;   /* Sector count low */
    cfis[5] = count >> 8;     /* Sector count high */
    cfis[6] = lba & 0xFF;     /* LBA0 */
    cfis[7] = (lba >> 8) & 0xFF;
    cfis[8] = (lba >> 16) & 0xFF;
    cfis[9] = (lba >> 24) & 0xFF;
    cfis[10] = (lba >> 32) & 0xFF; /* LBA4 */
    cfis[11] = (lba >> 40) & 0xFF; /* LBA5 */
    cfis[12] = 0; /* ICC */
    cfis[13] = 0; /* Control */

    /* PRDT: points to data buffer */
    prdt[0] = (uint32_t)(uintptr_t)data_buf; /* DBA low */
    prdt[1] = 0; /* DBA high */
    prdt[2] = (uint32_t)((count * 512) - 1) | (1u << 31); /* DBE + I */

    /* Copy data for write */
    if (write && buf) {
        for (uint16_t i = 0; i < count * 512 / 4; i++)
            ((uint32_t*)data_buf)[i] = ((uint32_t*)buf)[i];
    }

    /* Issue command */
    ahci_port_write32(port, AHCI_PORT_CI, 1u << 0);

    /* Wait for command to complete */
    for (volatile int i = 0; i < 1000000; i++) {
        if (!(ahci_port_read32(port, AHCI_PORT_CI) & (1u << 0))) {
            /* Command complete */
            if (ahci_port_read32(port, AHCI_PORT_TFD) & (TFD_BSY | TFD_DRQ)) {
                kprintf("[Kernel] AHCI: port %u command failed (TFD=0x%X)\n",
                        port, ahci_port_read32(port, AHCI_PORT_TFD));
                return -1;
            }
            if (!write && buf) {
                for (uint16_t i = 0; i < count * 512 / 4; i++)
                    ((uint32_t*)buf)[i] = ((uint32_t*)data_buf)[i];
            }
            return 0;
        }
    }
    kprintf("[Kernel] AHCI: port %u command timed out\n", port);
    return -1;
}

int ahci_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count) {
    /* Find which port this device is on */
    /* For simplicity, use port 0 if available */
    uint32_t port = 0;
    if (!ahci_ready || port >= AHCI_MAX_PORTS) return -1;
    if (!(ahci_ports_implemented & (1u << port))) return -1;
    if (ahci_port_types[port] != 1) return -1;
    if (count == 0 || count > 256) return -1;
    (void)buf;
    return ahci_exec_cmd(port, 0, lba, buf, count);
}

int ahci_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count) {
    uint32_t port = 0;
    if (!ahci_ready || port >= AHCI_MAX_PORTS) return -1;
    if (!(ahci_ports_implemented & (1u << port))) return -1;
    if (ahci_port_types[port] != 1) return -1;
    if (count == 0 || count > 256) return -1;
    return ahci_exec_cmd(port, 1, lba, (uint8_t*)buf, count);
}

int ahci_flush_cache(void) {
    if (!ahci_ready) return -1;
    uint32_t port = 0;
    if (!(ahci_ports_implemented & (1u << port))) return -1;
    /* FLUSH CACHE EXT command */
    /* ... implement using ahci_exec_cmd with cmd 0xEA ... */
    (void)port;
    return 0;
}
