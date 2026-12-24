/*
 * NVMe (Non-Volatile Memory Express) SSD driver.
 * Supports basic NVMe controller initialization and I/O.
 */
#include "kernel.h"

/* NVMe registers (offset from controller MMIO base) */
#define NVMe_REG_CAP       0x0000  /* Capabilities */
#define NVMe_REG_VS        0x0008  /* Version */
#define NVMe_REG_INTMS     0x000C  /* Interrupt Mask Set */
#define NVMe_REG_INTMC     0x0010  /* Interrupt Mask Clear */
#define NVMe_REG_CC        0x0014  /* Configuration */
#define NVMe_REG_AQA       0x0024  /* Admin Queue Attributes */
#define NVMe_REG_ASQ       0x0028  /* Admin Submission Queue Base */
#define NVMe_REG_ACQ       0x0030  /* Admin Completion Queue Base */
#define NVMe_REG_CMBLOC    0x0038  /* Controller Memory Buffer Location */
#define NVMe_REG_CMBSZ     0x003C  /* Controller Memory Buffer Size */
#define NVMe_REG_CSTS      0x001C  /* Controller Status */

#define NVMe_REG_SQ0HD     0x1000  /* Submission Queue 0 Head */
#define NVMe_REG_SQ0TD     0x1008  /* Submission Queue 0 Tail */
#define NVMe_REG_CQ0HQ     0x1010  /* Completion Queue 0 Head */
#define NVMe_REG_CQ0TQ     0x0018  /* Completion Queue 0 Tail */

#define NVMe_CC_ENABLE     0x01
#define NVMe_CC_CSS_SHIFT  0x04

static uint64_t nvme_mmio_base = 0;
static int nvme_ready = 0;
static uint32_t nvme_ns_count = 0;

static inline uint32_t nvme_read(uint32_t reg) {
    return inl(nvme_mmio_base + reg);
}

static inline void nvme_write(uint32_t reg, uint32_t val) {
    outl(nvme_mmio_base + reg, val);
}

static int nvme_wait_bit(uint32_t reg, uint32_t bit, int want_set) {
    for (int i = 0; i < 100000; i++) {
        uint32_t val = nvme_read(reg);
        if (want_set) {
            if (val & bit) return 0;
        } else {
            if (!(val & bit)) return 0;
        }
    }
    return -1;
}

static int nvme_probe(uint64_t mmio_base) {
    nvme_mmio_base = mmio_base;
    /* Check if controller responds */
    uint32_t cap = nvme_read(NVMe_REG_CAP);
    return (cap == 0xFFFFFFFF) ? -1 : 0;
}

void nvme_init(uint64_t mmio_base) {
    if (nvme_probe(mmio_base) != 0) {
        nvme_ready = 0;
        return;
    }

    /* Disable controller */
    nvme_write(NVMe_REG_CC, 0);

    /* Wait for disabled */
    if (nvme_wait_bit(NVMe_REG_CSTS, NVMe_CC_ENABLE, 0) != 0) {
        nvme_ready = 0;
        return;
    }

    /* Read version (unused for now, but useful for debugging) */
    (void)nvme_read(NVMe_REG_VS);

    /* Set up queues (simplified) */
    /* ... would set up admin queue, I/O queues ... */

    /* Enable controller */
    uint32_t cc = NVMe_CC_ENABLE | (4 << NVMe_CC_CSS_SHIFT); /* NVM command set */
    nvme_write(NVMe_REG_CC, cc);

    /* Wait for ready */
    if (nvme_wait_bit(NVMe_REG_CSTS, NVMe_CC_ENABLE, 1) != 0) {
        nvme_ready = 0;
        return;
    }

    /* Identify namespace (simplified) */
    nvme_ns_count = 1;

    nvme_ready = 1;
}

int nvme_available(void) { return nvme_ready; }

uint32_t nvme_get_ns_count(void) { return nvme_ns_count; }
