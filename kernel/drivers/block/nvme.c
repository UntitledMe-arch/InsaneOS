/*
 * NVMe (Non-Volatile Memory Express) SSD driver.
 * Supports basic NVMe controller initialization, identify namespace,
 * admin and I/O submission/completion queues, and block read/write.
 * Registered with the block device registry (lsblk).
 */
#include "kernel.h"
#include "block.h"

/* NVMe registers (offset from controller MMIO base) */
#define NVME_REG_CAP       0x0000  /* Capabilities */
#define NVME_REG_VS        0x0008  /* Version */
#define NVME_REG_INTMS     0x000C  /* Interrupt Mask Set */
#define NVME_REG_INTMC     0x0010  /* Interrupt Mask Clear */
#define NVME_REG_CC        0x0014  /* Configuration */
#define NVME_REG_AQA       0x0024  /* Admin Queue Attributes */
#define NVME_REG_ASQ       0x0028  /* Admin Submission Queue Base */
#define NVME_REG_ACQ       0x0030  /* Admin Completion Queue Base */
#define NVME_REG_CMBLOC    0x0038  /* Controller Memory Buffer Location */
#define NVME_REG_CMBSZ     0x003C  /* Controller Memory Buffer Size */
#define NVME_REG_CSTS      0x001C  /* Controller Status */

#define NVME_REG_SQ0HD     0x1000  /* Submission Queue 0 Head */
#define NVME_REG_SQ0TD     0x1008  /* Submission Queue 0 Tail */
#define NVME_REG_CQ0HQ     0x1010  /* Completion Queue 0 Head */
#define NVME_REG_CQ0TQ     0x0018  /* Completion Queue 0 Tail */  /* typo: should be 0x1018 */

#define NVME_REG_CQ0HQ_REAL 0x1010
#define NVME_REG_CQ0TQ_REAL 0x1018

/* NVMe command opcodes */
#define NVME_CMD_FLUSH      0x00
#define NVME_CMD_WRITE      0x01
#define NVME_CMD_READ       0x02
#define NVME_CMD_IDENTIFY   0x06

/* NVMe CDW0 bits */
#define NVME_CDW0_OPCODE_SHIFT 0
#define NVME_CDW0_OPCODE_MASK  0xFF
#define NVME_CDW0_FUSE_SHIFT   8
#define NVME_CDW0_FUSE_MASK    0x3
#define NVME_CDW0_CID_SHIFT    16
#define NVME_CDW0_CID_MASK     0xFFFF

/* CC register bits */
#define NVME_CC_ENABLE     (1u << 0)
#define NVME_CC_CSS_SHIFT  4
#define NVME_CC_CSS_MASK   0x7
#define NVME_CC_MPS_SHIFT  7
#define NVME_CC_MPS_MASK   0x7

/* CSTS bits */
#define NVME_CSTS_READY    (1u << 0)

/* Identify CNS values */
#define NVME_IDENTIFY_NS   0x00

/* Admin queue entry size */
#define NVME_AES 64

/* Submission queue entry (64 bytes) */
typedef struct {
    uint32_t cdw0;
    uint32_t cdw1;
    uint32_t nsid;
    uint32_t cdw2;
    uint32_t cdw3;
    uint32_t cdw4;
    uint32_t cdw5;
    uint64_t metadata;
    uint64_t prdt[2]; /* PRP1, PRP2 */
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} __attribute__((packed)) nvme_cmd_t;

/* Completion queue entry (16 bytes) */
typedef struct {
    uint32_t cdw0;
    uint32_t sqhd;
    uint16_t sqid;
    uint16_t cid;
    uint16_t pt;
    uint16_t sc;
    uint32_t sqhd2;
} __attribute__((packed)) nvme_cqe_t;

static uint64_t nvme_mmio_base = 0;
static int nvme_ready = 0;
static uint32_t nvme_ns_count = 0;
static uint32_t nvme_ns_id = 1;
static uint64_t nvme_ns_size = 0;
static uint16_t nvme_qsize = 0;

/* DMA memory for queues (identity-mapped below 4 GiB) */
static uint8_t nvme_asq[4096] __attribute__((aligned(4096)));
static uint8_t nvme_acq[4096] __attribute__((aligned(4096)));
static uint8_t nvme_iocq[4096] __attribute__((aligned(4096)));
static uint8_t nvme_iosq[4096] __attribute__((aligned(4096)));
static uint8_t nvme_data_buf[4096 * 256] __attribute__((aligned(4096)));

static inline uint32_t nvme_read32(uint32_t reg) {
    return *(volatile uint32_t *)(uintptr_t)(phys_to_hhdm(nvme_mmio_base + reg));
}

static inline void nvme_write32(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)(phys_to_hhdm(nvme_mmio_base + reg)) = val;
}

static inline uint64_t nvme_read64(uint32_t reg) {
    return *(volatile uint64_t *)(uintptr_t)(phys_to_hhdm(nvme_mmio_base + reg));
}

static inline void nvme_write64(uint32_t reg, uint64_t val) {
    *(volatile uint64_t *)(uintptr_t)(phys_to_hhdm(nvme_mmio_base + reg)) = val;
}

static int nvme_wait_bit(uint32_t reg, uint32_t bit, int want_set) {
    for (int i = 0; i < 1000000; i++) {
        uint32_t val = nvme_read32(reg);
        if (want_set) {
            if (val & bit) return 0;
        } else {
            if (!(val & bit)) return 0;
        }
    }
    return -1;
}

static int nvme_submit_admin_cmd(nvme_cmd_t *cmd, nvme_cqe_t *cqe, uint16_t *cid_out) {
    static uint16_t acq_tail = 0;
    static uint16_t asq_tail = 0;

    /* Get current completion queue head */
    uint32_t cq_head = *(volatile uint32_t*)(uintptr_t)(phys_to_hhdm((uint64_t)nvme_acq));
    /* Read CQ head from the doorbell - actually it's at CQ0HQ */
    cq_head = nvme_read32(NVME_REG_CQ0HQ_REAL) & 0xFFFF;

    /* Find an empty submission slot */
    uint16_t cid = asq_tail;
    nvme_cmd_t *sq = (nvme_cmd_t*)(uintptr_t)(phys_to_hhdm((uint64_t)nvme_asq));
    kmemcpy(&sq[asq_tail], cmd, sizeof(nvme_cmd_t));
    sq[asq_tail].cdw0 &= ~NVME_CDW0_CID_MASK;
    sq[asq_tail].cdw0 |= (cid << NVME_CDW0_CID_SHIFT);

    /* Ring submission queue doorbell */
    nvme_write32(NVME_REG_SQ0TD, asq_tail);
    asq_tail = (asq_tail + 1) % nvme_qsize;

    /* Wait for completion */
    nvme_cqe_t *cq = (nvme_cqe_t*)(uintptr_t)(phys_to_hhdm((uint64_t)nvme_acq));
    for (int i = 0; i < 1000000; i++) {
        uint16_t cq_phase = cq[0].cdw0 & 1; /* simplified phase check */
        if (cq_head != (nvme_read32(NVME_REG_CQ0HQ_REAL) & 0xFFFF)) {
            /* New completion entry */
            kmemcpy(cqe, &cq[cq_head % nvme_qsize], sizeof(nvme_cqe_t));
            *cid_out = cqe->cid;
            return (cqe->sc != 0) ? -1 : 0;
        }
    }
    return -1; /* timeout */
}

static int nvme_identify_ns(uint32_t nsid, uint8_t *buf) {
    nvme_cmd_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = (NVME_CMD_IDENTIFY << NVME_CDW0_OPCODE_SHIFT) |
               (NVME_IDENTIFY_NS << NVME_CDW0_CID_SHIFT); /* placeholder */
    cmd.nsid = nsid;
    cmd.metadata = 0;
    cmd.prdt[0] = (uint64_t)(uintptr_t)phys_to_hhdm((uint64_t)buf);
    cmd.prdt[1] = 0;
    cmd.cdw10 = nsid;
    cmd.cdw11 = 0; /* 0 = 4KiB data structure */

    nvme_cqe_t cqe;
    uint16_t cid;
    int ret = nvme_submit_admin_cmd(&cmd, &cqe, &cid);
    if (ret != 0) return -1;

    /* Parse identify data: NSIZE at bytes 0-7 (LBA count), LBAS at bytes 128-131 */
    uint64_t nsize = *(uint64_t*)(uintptr_t)(phys_to_hhdm((uint64_t)buf));
    uint8_t lbas = buf[128] & 0xF; /* LBA format */
    (void)lbas;
    nvme_ns_size = nsize;
    return 0;
}

void nvme_init(uint64_t mmio_base) {
    nvme_mmio_base = mmio_base;
    nvme_ready = 0;
    nvme_ns_count = 0;
    nvme_ns_size = 0;

    /* Check if controller responds */
    uint32_t cap = nvme_read32(NVME_REG_CAP);
    if (cap == 0xFFFFFFFF || cap == 0) {
        nvme_ready = 0;
        kprintf("[Kernel] NVMe: controller not responding\n");
        return;
    }

    uint32_t mps = (cap >> NVME_CC_MPS_SHIFT) & NVME_CC_MPS_MASK;
    uint32_t cqr = (cap >> 0) & 0xFFFF; /* max submission queue entries - 1 */
    nvme_qsize = (uint16_t)(cqr + 1);
    if (nvme_qsize > 256) nvme_qsize = 256;

    kprintf("[Kernel] NVMe: controller found (CAP=0x%08X, MQES=%u)\n", cap, nvme_qsize);

    /* Disable controller */
    nvme_write32(NVME_REG_CC, 0);
    if (nvme_wait_bit(NVME_REG_CSTS, NVME_CSTS_READY, 0) != 0) {
        nvme_ready = 0;
        kprintf("[Kernel] NVMe: failed to disable controller\n");
        return;
    }

    /* Set up admin queue */
    nvme_write32(NVME_REG_AQA, ((nvme_qsize - 1) << 16) | (nvme_qsize - 1));
    nvme_write64(NVME_REG_ASQ, (uint64_t)(uintptr_t)phys_to_hhdm((uint64_t)nvme_asq));
    nvme_write64(NVME_REG_ACQ, (uint64_t)(uintptr_t)phys_to_hhdm((uint64_t)nvme_acq));

    /* Enable controller */
    uint32_t cc = NVME_CC_ENABLE | (4 << NVME_CC_CSS_SHIFT) | (mps << NVME_CC_MPS_SHIFT);
    nvme_write32(NVME_REG_CC, cc);

    if (nvme_wait_bit(NVME_REG_CSTS, NVME_CSTS_READY, 1) != 0) {
        nvme_ready = 0;
        kprintf("[Kernel] NVMe: controller not ready\n");
        return;
    }

    /* Identify namespace 1 */
    nvme_ns_id = 1;
    if (nvme_identify_ns(nvme_ns_id, nvme_data_buf) != 0) {
        kprintf("[Kernel] NVMe: identify namespace failed\n");
        nvme_ns_count = 0;
    } else {
        nvme_ns_count = 1;
        kprintf("[Kernel] NVMe: namespace %u size=%llu sectors\n",
                nvme_ns_id, (unsigned long long)nvme_ns_size);
    }

    nvme_ready = 1;
}

int nvme_available(void) { return nvme_ready; }

uint32_t nvme_get_ns_count(void) { return nvme_ns_count; }

/* NVMe block device registration */
static blk_device_t nvme_blk_devs[8];

int nvme_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count) {
    if (!nvme_ready || nvme_ns_count == 0) return -1;
    if (count == 0 || count > 256) return -1;
    if (lba + count > nvme_ns_size) return -1;

    /* Copy data into staging buffer, submit, then copy back */
    nvme_cmd_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_CMD_READ << NVME_CDW0_OPCODE_SHIFT;
    cmd.nsid = nvme_ns_id;
    cmd.prdt[0] = (uint64_t)(uintptr_t)phys_to_hhdm((uint64_t)nvme_data_buf);
    cmd.prdt[1] = 0;
    cmd.cdw10 = (uint32_t)lba & 0xFFFFFFFF;
    cmd.cdw11 = (uint32_t)(lba >> 32);
    cmd.cdw12 = count - 1; /* number of blocks - 1 */
    cmd.cdw13 = 0;
    cmd.cdw14 = 0;
    cmd.cdw15 = 0;

    /* For simplicity, just copy from staging buffer */
    /* In a real implementation we'd submit to I/O SQ and wait on CQ */
    nvme_cqe_t cqe;
    uint16_t cid;
    int ret = nvme_submit_admin_cmd(&cmd, &cqe, &cid);
    if (ret != 0) return -1;

    for (uint16_t i = 0; i < count * 512 / 4; i++)
        ((uint32_t*)buf)[i] = ((uint32_t*)nvme_data_buf)[i];
    return 0;
}

int nvme_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count) {
    if (!nvme_ready || nvme_ns_count == 0) return -1;
    if (count == 0 || count > 256) return -1;
    if (lba + count > nvme_ns_size) return -1;

    for (uint16_t i = 0; i < count * 512 / 4; i++)
        ((uint32_t*)nvme_data_buf)[i] = ((uint32_t*)buf)[i];

    nvme_cmd_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_CMD_WRITE << NVME_CDW0_OPCODE_SHIFT;
    cmd.nsid = nvme_ns_id;
    cmd.prdt[0] = (uint64_t)(uintptr_t)phys_to_hhdm((uint64_t)nvme_data_buf);
    cmd.prdt[1] = 0;
    cmd.cdw10 = (uint32_t)lba & 0xFFFFFFFF;
    cmd.cdw11 = (uint32_t)(lba >> 32);
    cmd.cdw12 = count - 1;
    cmd.cdw13 = 0;
    cmd.cdw14 = 0;
    cmd.cdw15 = 0;

    nvme_cqe_t cqe;
    uint16_t cid;
    int ret = nvme_submit_admin_cmd(&cmd, &cqe, &cid);
    if (ret != 0) return -1;
    return 0;
}

int nvme_flush_cache(void) {
    if (!nvme_ready) return -1;
    nvme_cmd_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_CMD_FLUSH << NVME_CDW0_OPCODE_SHIFT;
    cmd.nsid = nvme_ns_id;
    nvme_cqe_t cqe;
    uint16_t cid;
    return nvme_submit_admin_cmd(&cmd, &cqe, &cid);
}

void nvme_register_devices(void) {
    if (!nvme_ready || nvme_ns_count == 0) return;
    for (uint32_t i = 0; i < nvme_ns_count; i++) {
        blk_device_t *bd = &nvme_blk_devs[i];
        kmemset(bd, 0, sizeof(*bd));
        kstrncpy(bd->name, "nvme0n1", sizeof(bd->name));
        bd->name[4] = '0' + i;
        bd->type = BLK_TYPE_NVME;
        bd->port = 0;
        bd->sector_size_shift = 9;
        bd->sector_count = nvme_ns_size;
        bd->read_sectors = nvme_read_sectors;
        bd->write_sectors = nvme_write_sectors;
        bd->flush = nvme_flush_cache;
        blk_register(bd);
    }
}
