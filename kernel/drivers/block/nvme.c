/*
 * NVMe (Non-Volatile Memory Express) SSD driver.
 *
 * Polled NVMe controller + namespace driver:
 *   - maps the controller MMIO BAR (with doorbell stride from CAP.DSTRD)
 *   - allocates all admin/IO queues and DMA buffers via blk_dma_alloc()
 *   - brings the controller up in NVM command set mode (4 KiB pages)
 *   - discovers active namespaces via Identify (Controller, Active NS List,
 *     Namespace) and creates one I/O CQ/SQ pair (qid 1)
 *   - submits namespace read/write/flush commands on the I/O queue with
 *     PRP chains and MDTS-aware chunking into a bounce buffer
 *   - registers each active namespace with the block device registry
 */
#include "kernel.h"
#include "block.h"

/* ------------------------------------------------------------------ */
/* NVMe controller registers (offsets from BAR0)                      */
/* ------------------------------------------------------------------ */
#define NVME_REG_CAP        0x0000u  /* Controller Capabilities (64-bit) */
#define NVME_REG_VS         0x0008u  /* Version */
#define NVME_REG_INTMS      0x000Cu  /* Interrupt Mask Set */
#define NVME_REG_INTMC      0x0010u  /* Interrupt Mask Clear */
#define NVME_REG_CC         0x0014u  /* Controller Configuration */
#define NVME_REG_CSTS       0x001Cu  /* Controller Status */
#define NVME_REG_AQA        0x0024u  /* Admin Queue Attributes */
#define NVME_REG_ASQ        0x0028u  /* Admin Submission Queue Base (64-bit) */
#define NVME_REG_ACQ        0x0030u  /* Admin Completion Queue Base (64-bit) */

#define NVME_REG_DOORBELL_BASE 0x1000u

/* CAP fields */
#define NVME_CAP_MQES_MASK   0xFFFFULL
#define NVME_CAP_DSTRD_SHIFT 32
#define NVME_CAP_MPSMIN_SHIFT 48

/* CC fields */
#define NVME_CC_ENABLE       (1u << 0)
#define NVME_CC_CSS_SHIFT    4u
#define NVME_CC_CSS_MASK     0x7u
#define NVME_CC_MPS_SHIFT    7u
#define NVME_CC_MPS_MASK     0x7u
#define NVME_CC_IOSQES_SHIFT 16u   /* 6 => 64-byte submission queue entry */
#define NVME_CC_IOCQES_SHIFT 20u   /* 4 => 16-byte completion queue entry */

/* CSTS bits */
#define NVME_CSTS_RDY       (1u << 0)
#define NVME_CSTS_CFS       (1u << 1)

/* Admin opcodes */
#define NVME_ADM_IDENTIFY    0x06u
#define NVME_ADM_CREATE_SQ   0x01u
#define NVME_ADM_CREATE_CQ   0x05u

/* NVM I/O opcodes */
#define NVME_CMD_FLUSH       0x00u
#define NVME_CMD_WRITE       0x01u
#define NVME_CMD_READ        0x02u

/* Identify CNS values */
#define NVME_CNS_NS          0x00u
#define NVME_CNS_CTRL        0x01u
#define NVME_CNS_NS_LIST     0x02u

/* Limits / sizes */
#define NVME_MAX_NAMESPACES  16u
#define NVME_MAX_QDEPTH      64u
#define NVME_DMA_PAGE        4096u
#define NVME_BOUNCE_BYTES    (1024u * 1024u)  /* 1 MiB */
#define NVME_PRP_LIST_ENTRIES 511u            /* usable entries in one 4K page */
#define NVME_CTRL_TIMEOUT_MS 2000ULL
#define NVME_IO_TIMEOUT_MS   5000ULL
#define NVME_POLL_MAX_ITER   200000000u

/* Submission queue entry: exactly 64 bytes, naturally aligned. */
typedef struct {
    uint32_t cdw0;   /* opcode bits 7:0, CID bits 31:16 */
    uint32_t nsid;
    uint32_t cdw2;
    uint32_t cdw3;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} nvme_sqe_t;

/* Completion queue entry: exactly 16 bytes, naturally aligned. */
typedef struct {
    uint32_t dw0;     /* command specific result (low) */
    uint32_t dw1;     /* command specific result (high) */
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;  /* bit 0 = phase, bits 15:1 status */
} nvme_cqe_t;

_Static_assert(sizeof(nvme_sqe_t) == 64, "NVMe SQE must be 64 bytes");
_Static_assert(sizeof(nvme_cqe_t) == 16, "NVMe CQE must be 16 bytes");

typedef struct {
    blk_dma_t sq;
    blk_dma_t cq;
    uint16_t qsize;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t next_cid;
    uint8_t cq_phase;
} nvme_queue_t;

typedef struct {
    uint32_t nsid;
    uint64_t nsze;
    uint32_t lbads;
    uint32_t sector_size;
    bool valid;
} nvme_ns_t;

/* Controller state */
static uint64_t nvme_mmio_base = 0;
static uint64_t nvme_mmio_virt = 0;
static uint32_t nvme_doorbell_stride = 4;
static uint16_t nvme_qsize = 0;
static uint32_t nvme_mdts = 0;
static int nvme_ready = 0;

/* DMA state */
static nvme_queue_t nvme_admin_q;
static nvme_queue_t nvme_io_q;
static blk_dma_t nvme_identify_dma;
static blk_dma_t nvme_bounce_dma;
static blk_dma_t nvme_prp_dma;

/* Namespace state */
static nvme_ns_t nvme_namespaces[NVME_MAX_NAMESPACES];
static uint32_t nvme_ns_count = 0;

/* Block device registration state */
static blk_device_t nvme_blk_devs[NVME_MAX_NAMESPACES];
static int nvme_devices_registered = 0;

/* Serializes all queue access (admin queue during init, I/O queue at runtime) */
static blk_spinlock_t nvme_lock;

/* Forward declarations */
int nvme_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int nvme_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int nvme_flush_cache(blk_device_t *dev);

/* ------------------------------------------------------------------ */
/* MMIO helpers                                                       */
/* ------------------------------------------------------------------ */
static inline uint32_t nvme_read32(uint32_t reg) {
    return *(volatile uint32_t *)(uintptr_t)(nvme_mmio_virt + reg);
}

static inline void nvme_write32(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)(nvme_mmio_virt + reg) = val;
}

static inline uint64_t nvme_read64(uint32_t reg) {
    return *(volatile uint64_t *)(uintptr_t)(nvme_mmio_virt + reg);
}

static inline void nvme_write64(uint32_t reg, uint64_t val) {
    *(volatile uint64_t *)(uintptr_t)(nvme_mmio_virt + reg) = val;
}

static inline void nvme_mb(void) {
    __asm__ volatile ("mfence" ::: "memory");
}

static inline void nvme_pause(void) {
    __asm__ volatile ("pause" ::: "memory");
}

static inline uint32_t nvme_db_offset(uint32_t index) {
    /* Doorbell 0 = SQ0TDBL, 1 = CQ0HDBL, 2 = SQ1TDBL, 3 = CQ1HDBL */
    return NVME_REG_DOORBELL_BASE + index * nvme_doorbell_stride;
}

/* ------------------------------------------------------------------ */
/* Little-endian parsing helpers (identify structures are byte arrays) */
/* ------------------------------------------------------------------ */
static uint32_t nvme_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t nvme_rd64(const uint8_t *p) {
    return (uint64_t)nvme_rd32(p) | ((uint64_t)nvme_rd32(p + 4) << 32);
}

/* Wait for CSTS bit to reach desired state. Returns 0 on success, -1 on
 * timeout, -2 on controller fatal status. */
static int nvme_wait_csts(uint32_t bit, int want_set, uint64_t timeout_ms) {
    uint64_t start = timer_ms();
    for (uint32_t i = 0; ; i++) {
        uint32_t csts = nvme_read32(NVME_REG_CSTS);
        if (csts & NVME_CSTS_CFS)
            return -2;
        if (want_set) {
            if (csts & bit) return 0;
        } else {
            if ((csts & bit) == 0) return 0;
        }
        if ((i & 0xFFu) == 0) {
            nvme_pause();
            if ((timer_ms() - start) >= timeout_ms)
                return -1;
        }
        if (i >= NVME_POLL_MAX_ITER)
            return -1;
    }
}

static void nvme_disable_controller(void) {
    if (!nvme_mmio_virt) return;
    nvme_write32(NVME_REG_CC, 0);
    (void)nvme_wait_csts(NVME_CSTS_RDY, 0, NVME_CTRL_TIMEOUT_MS);
}

/* ------------------------------------------------------------------ */
/* DMA allocation / teardown                                          */
/* ------------------------------------------------------------------ */
static void nvme_release_dma(void) {
    blk_dma_free(&nvme_admin_q.sq);
    blk_dma_free(&nvme_admin_q.cq);
    blk_dma_free(&nvme_io_q.sq);
    blk_dma_free(&nvme_io_q.cq);
    blk_dma_free(&nvme_identify_dma);
    blk_dma_free(&nvme_bounce_dma);
    blk_dma_free(&nvme_prp_dma);
    kmemset(&nvme_admin_q, 0, sizeof(nvme_admin_q));
    kmemset(&nvme_io_q, 0, sizeof(nvme_io_q));
    kmemset(&nvme_identify_dma, 0, sizeof(nvme_identify_dma));
    kmemset(&nvme_bounce_dma, 0, sizeof(nvme_bounce_dma));
    kmemset(&nvme_prp_dma, 0, sizeof(nvme_prp_dma));
}

static void nvme_zero_dma(void) {
    if (nvme_admin_q.sq.virt)
        kmemset(nvme_admin_q.sq.virt, 0, nvme_admin_q.sq.size);
    if (nvme_admin_q.cq.virt)
        kmemset(nvme_admin_q.cq.virt, 0, nvme_admin_q.cq.size);
    if (nvme_io_q.sq.virt)
        kmemset(nvme_io_q.sq.virt, 0, nvme_io_q.sq.size);
    if (nvme_io_q.cq.virt)
        kmemset(nvme_io_q.cq.virt, 0, nvme_io_q.cq.size);
    if (nvme_identify_dma.virt)
        kmemset(nvme_identify_dma.virt, 0, nvme_identify_dma.size);
    if (nvme_bounce_dma.virt)
        kmemset(nvme_bounce_dma.virt, 0, nvme_bounce_dma.size);
    if (nvme_prp_dma.virt)
        kmemset(nvme_prp_dma.virt, 0, nvme_prp_dma.size);
}

/* ------------------------------------------------------------------ */
/* Queue submission / completion polling                              */
/* ------------------------------------------------------------------ */
static int nvme_submit_cmd(nvme_queue_t *q, uint32_t sq_db, uint32_t cq_db,
                           nvme_sqe_t *cmd, nvme_cqe_t *out_cqe) {
    if (!q || !cmd || q->qsize < 2 || !q->sq.virt || !q->cq.virt)
        return -1;

    nvme_sqe_t *sq = (nvme_sqe_t *)q->sq.virt;
    uint16_t tail = q->sq_tail;
    uint16_t cid = q->next_cid++;

    cmd->cdw0 = (cmd->cdw0 & 0x0000FFFFu) | ((uint32_t)cid << 16);
    kmemcpy(&sq[tail], cmd, sizeof(*cmd));

    /* Ensure the SQE is visible before publishing the new tail. */
    nvme_mb();
    q->sq_tail = (uint16_t)((tail + 1) % q->qsize);
    nvme_write32(sq_db, (uint32_t)q->sq_tail);

    volatile nvme_cqe_t *cq = (volatile nvme_cqe_t *)q->cq.virt;
    uint16_t head = q->cq_head;
    uint64_t start = timer_ms();

    for (uint32_t i = 0; ; i++) {
        uint16_t status = cq[head].status;
        if ((status & 1u) == (uint16_t)q->cq_phase) {
            nvme_mb();
            nvme_cqe_t entry;
            entry.dw0 = cq[head].dw0;
            entry.dw1 = cq[head].dw1;
            entry.sq_head = cq[head].sq_head;
            entry.sq_id = cq[head].sq_id;
            entry.cid = cq[head].cid;
            entry.status = cq[head].status;
            nvme_mb();

            /* Consume the completion and ring the CQ head doorbell. */
            q->cq_head = (uint16_t)((head + 1) % q->qsize);
            if (q->cq_head == 0)
                q->cq_phase ^= 1u;
            nvme_write32(cq_db, (uint32_t)q->cq_head);

            if (out_cqe)
                *out_cqe = entry;

            if ((entry.status >> 1) != 0) {
                kprintf("[Kernel] NVMe: command 0x%02X failed (status=0x%04X cid=%u)\n",
                        (unsigned)(cmd->cdw0 & 0xFFu),
                        (unsigned)entry.status, (unsigned)entry.cid);
                return -1;
            }
            if (entry.cid != cid) {
                kprintf("[Kernel] NVMe: CID mismatch (expected %u got %u)\n",
                        (unsigned)cid, (unsigned)entry.cid);
                return -1;
            }
            return 0;
        }

        if ((i & 0xFFu) == 0) {
            nvme_pause();
            if ((timer_ms() - start) >= NVME_IO_TIMEOUT_MS) {
                kprintf("[Kernel] NVMe: command timeout (opcode=0x%02X cid=%u)\n",
                        (unsigned)(cmd->cdw0 & 0xFFu), (unsigned)cid);
                return -1;
            }
        }
        if (i >= NVME_POLL_MAX_ITER) {
            kprintf("[Kernel] NVMe: command timeout (opcode=0x%02X cid=%u)\n",
                    (unsigned)(cmd->cdw0 & 0xFFu), (unsigned)cid);
            return -1;
        }
    }
}

static int nvme_admin_submit(nvme_sqe_t *cmd) {
    return nvme_submit_cmd(&nvme_admin_q, nvme_db_offset(0),
                           nvme_db_offset(1), cmd, NULL);
}

static int nvme_io_submit(nvme_sqe_t *cmd) {
    return nvme_submit_cmd(&nvme_io_q, nvme_db_offset(2),
                           nvme_db_offset(3), cmd, NULL);
}

/* ------------------------------------------------------------------ */
/* Admin commands                                                     */
/* ------------------------------------------------------------------ */
static int nvme_identify(uint32_t nsid, uint32_t cns) {
    nvme_sqe_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_ADM_IDENTIFY;
    cmd.nsid = nsid;
    cmd.prp1 = nvme_identify_dma.phys;
    cmd.cdw10 = cns;
    return nvme_admin_submit(&cmd);
}

static int nvme_create_io_cq(uint16_t qid, uint16_t qsize, uint64_t prp1) {
    nvme_sqe_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_ADM_CREATE_CQ;
    cmd.prp1 = prp1;
    cmd.cdw10 = (uint32_t)qid | ((uint32_t)(qsize - 1u) << 16);
    cmd.cdw11 = 1u; /* PC=1, IEN=0, IV=0 */
    return nvme_admin_submit(&cmd);
}

static int nvme_create_io_sq(uint16_t qid, uint16_t qsize, uint16_t cqid,
                             uint64_t prp1) {
    nvme_sqe_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_ADM_CREATE_SQ;
    cmd.prp1 = prp1;
    cmd.cdw10 = (uint32_t)qid | ((uint32_t)(qsize - 1u) << 16);
    cmd.cdw11 = 1u | ((uint32_t)cqid << 16); /* PC=1, CQID */
    return nvme_admin_submit(&cmd);
}

/* ------------------------------------------------------------------ */
/* PRP chain and transfer chunking                                    */
/* ------------------------------------------------------------------ */
static int nvme_setup_prps(nvme_sqe_t *cmd, uint64_t phys, uint32_t bytes) {
    cmd->prp1 = phys;
    cmd->prp2 = 0;
    if (bytes == 0)
        return 0;

    uint32_t pages = (bytes + (NVME_DMA_PAGE - 1u)) / NVME_DMA_PAGE;
    if (pages <= 1u)
        return 0;
    if (pages == 2u) {
        cmd->prp2 = phys + NVME_DMA_PAGE;
        return 0;
    }
    if ((pages - 1u) > NVME_PRP_LIST_ENTRIES)
        return -1;

    uint64_t *list = (uint64_t *)nvme_prp_dma.virt;
    for (uint32_t i = 1u; i < pages; i++)
        list[i - 1u] = phys + (uint64_t)i * NVME_DMA_PAGE;
    nvme_mb();
    cmd->prp2 = nvme_prp_dma.phys;
    return 0;
}

static uint32_t nvme_max_chunk_sectors(uint32_t sector_size) {
    if (sector_size == 0)
        return 0;

    uint64_t max_bytes = nvme_bounce_dma.size;
    if (nvme_mdts != 0 && nvme_mdts < 8u) {
        /* max_bytes = (1 << MDTS) * 4096 */
        max_bytes = 1ULL << (nvme_mdts + 12u);
    }
    if (max_bytes > nvme_bounce_dma.size)
        max_bytes = nvme_bounce_dma.size;
    /* One PRP list page can describe at most 512 pages total. */
    if (max_bytes > 512ULL * NVME_DMA_PAGE)
        max_bytes = 512ULL * NVME_DMA_PAGE;

    uint64_t max_sectors = max_bytes / sector_size;
    if (max_sectors == 0)
        return 0;
    if (max_sectors > 65536ULL)
        max_sectors = 65536ULL;
    return (uint32_t)max_sectors;
}

/* ------------------------------------------------------------------ */
/* Namespace lookup                                                   */
/* ------------------------------------------------------------------ */
static nvme_ns_t *nvme_ns_lookup(uint32_t nsid) {
    for (uint32_t i = 0; i < nvme_ns_count; i++) {
        if (nvme_namespaces[i].valid && nvme_namespaces[i].nsid == nsid)
            return &nvme_namespaces[i];
    }
    return NULL;
}

static nvme_ns_t *nvme_ns_from_dev(blk_device_t *dev) {
    if (!dev)
        return NULL;

    if (dev->driver_data) {
        nvme_ns_t *cand = (nvme_ns_t *)dev->driver_data;
        for (uint32_t i = 0; i < NVME_MAX_NAMESPACES; i++) {
            if (cand == &nvme_namespaces[i] && cand->valid)
                return cand;
        }
    }
    /* Partitions inherit port/driver_data; fall back to port == nsid. */
    return nvme_ns_lookup((uint32_t)dev->port);
}

/* ------------------------------------------------------------------ */
/* Public namespace helpers                                           */
/* ------------------------------------------------------------------ */
uint32_t nvme_get_ns_count(void) {
    return nvme_ns_count;
}

uint64_t nvme_get_ns_size(uint32_t nsid) {
    nvme_ns_t *ns = nvme_ns_lookup(nsid);
    return ns ? ns->nsze : 0;
}

uint32_t nvme_get_ns_sector_size(uint32_t nsid) {
    nvme_ns_t *ns = nvme_ns_lookup(nsid);
    return ns ? ns->sector_size : 0;
}

/* ------------------------------------------------------------------ */
/* Initialization                                                     */
/* ------------------------------------------------------------------ */
void nvme_init(uint64_t mmio_base) {
    int ctrl_enabled = 0;

    if (nvme_mmio_virt) {
        nvme_disable_controller();
        nvme_release_dma();
    }

    nvme_ready = 0;
    nvme_mmio_base = mmio_base;
    nvme_mmio_virt = 0;
    nvme_doorbell_stride = 4;
    nvme_qsize = 0;
    nvme_mdts = 0;
    nvme_ns_count = 0;
    nvme_devices_registered = 0;
    kmemset(nvme_namespaces, 0, sizeof(nvme_namespaces));
    kmemset(&nvme_admin_q, 0, sizeof(nvme_admin_q));
    kmemset(&nvme_io_q, 0, sizeof(nvme_io_q));
    kmemset(&nvme_identify_dma, 0, sizeof(nvme_identify_dma));
    kmemset(&nvme_bounce_dma, 0, sizeof(nvme_bounce_dma));
    kmemset(&nvme_prp_dma, 0, sizeof(nvme_prp_dma));

    /* Map enough for the controller registers. Doorbells need
     * 0x1000 + 4 * stride; first map at least 0x2000 to read CAP.DSTRD. */
    uint64_t mapped = vmm_map_mmio(mmio_base, 0x2000ULL);
    if (!mapped) {
        kprintf("[Kernel] NVMe: failed to map MMIO BAR 0x%lX\n",
                (unsigned long)mmio_base);
        return;
    }
    uint64_t phys_off = mmio_base & 0xFFFULL;
    nvme_mmio_virt = mapped + phys_off;

    uint64_t cap = nvme_read64(NVME_REG_CAP);
    if (cap == 0 || cap == ~0ULL) {
        kprintf("[Kernel] NVMe: controller not responding (CAP=0x%lX)\n",
                (unsigned long)cap);
        goto fail;
    }

    uint64_t mqes = cap & NVME_CAP_MQES_MASK;
    uint32_t dstrd = (uint32_t)((cap >> NVME_CAP_DSTRD_SHIFT) & 0xFULL);
    uint64_t stride = 4ULL << dstrd;
    uint64_t map_size = NVME_REG_DOORBELL_BASE + 4ULL * stride;
    if (map_size < 0x2000ULL)
        map_size = 0x2000ULL;

    if (map_size > 0x2000ULL) {
        uint64_t full = vmm_map_mmio(mmio_base, map_size);
        if (!full) {
            kprintf("[Kernel] NVMe: failed to map doorbell range 0x%llX\n",
                    (unsigned long long)map_size);
            goto fail;
        }
        nvme_mmio_virt = full + phys_off;
    }

    uint32_t mpsmin = (uint32_t)((cap >> NVME_CAP_MPSMIN_SHIFT) & 0xFULL);
    kprintf("[Kernel] NVMe: controller found (CAP=0x%lX, MQES=%u, DSTRD=%u)\n",
            (unsigned long)cap, (unsigned)mqes, (unsigned)dstrd);
    if (mpsmin != 0) {
        kprintf("[Kernel] NVMe: unsupported MPSMIN=%u (need 4 KiB pages)\n",
                (unsigned)mpsmin);
        goto fail;
    }
    nvme_doorbell_stride = (uint32_t)stride;

    /* Polled driver: mask all controller interrupts. */
    nvme_write32(NVME_REG_INTMS, 0xFFFFFFFFu);

    /* Reset the controller and wait for CSTS.RDY to clear. */
    nvme_write32(NVME_REG_CC, 0);
    int wr = nvme_wait_csts(NVME_CSTS_RDY, 0, NVME_CTRL_TIMEOUT_MS);
    if (wr != 0) {
        if (wr == -2)
            kprintf("[Kernel] NVMe: controller fatal status during reset\n");
        else
            kprintf("[Kernel] NVMe: failed to disable controller\n");
        goto fail;
    }

    /* Allocate all DMA memory with blk_dma_alloc(). */
    if (blk_dma_alloc(NVME_DMA_PAGE, &nvme_admin_q.sq) != 0 ||
        blk_dma_alloc(NVME_DMA_PAGE, &nvme_admin_q.cq) != 0 ||
        blk_dma_alloc(NVME_DMA_PAGE, &nvme_io_q.sq) != 0 ||
        blk_dma_alloc(NVME_DMA_PAGE, &nvme_io_q.cq) != 0 ||
        blk_dma_alloc(NVME_DMA_PAGE, &nvme_identify_dma) != 0 ||
        blk_dma_alloc(NVME_BOUNCE_BYTES, &nvme_bounce_dma) != 0 ||
        blk_dma_alloc(NVME_DMA_PAGE, &nvme_prp_dma) != 0) {
        kprintf("[Kernel] NVMe: failed to allocate DMA memory\n");
        goto fail;
    }
    nvme_zero_dma();

    uint32_t qsize = (uint32_t)mqes + 1u;
    if (qsize > NVME_MAX_QDEPTH)
        qsize = NVME_MAX_QDEPTH;
    if (qsize < 2u)
        qsize = 2u;
    nvme_qsize = (uint16_t)qsize;

    nvme_admin_q.qsize = nvme_qsize;
    nvme_admin_q.sq_tail = 0;
    nvme_admin_q.cq_head = 0;
    nvme_admin_q.next_cid = 0;
    nvme_admin_q.cq_phase = 1;
    nvme_io_q.qsize = nvme_qsize;
    nvme_io_q.sq_tail = 0;
    nvme_io_q.cq_head = 0;
    nvme_io_q.next_cid = 0;
    nvme_io_q.cq_phase = 1;

    /* Program admin queues and enable the controller in NVM mode. */
    uint32_t aqa = ((qsize - 1u) << 16) | (qsize - 1u);
    nvme_write32(NVME_REG_AQA, aqa);
    nvme_write64(NVME_REG_ASQ, nvme_admin_q.sq.phys);
    nvme_write64(NVME_REG_ACQ, nvme_admin_q.cq.phys);

    /* EN=1, CSS=0 (NVM), MPS=0 (4 KiB), IOSQES=6, IOCQES=4 */
    uint32_t cc = NVME_CC_ENABLE |
                  ((0u & NVME_CC_CSS_MASK) << NVME_CC_CSS_SHIFT) |
                  ((0u & NVME_CC_MPS_MASK) << NVME_CC_MPS_SHIFT) |
                  (6u << NVME_CC_IOSQES_SHIFT) |
                  (4u << NVME_CC_IOCQES_SHIFT);
    nvme_write32(NVME_REG_CC, cc);
    ctrl_enabled = 1;

    wr = nvme_wait_csts(NVME_CSTS_RDY, 1, NVME_CTRL_TIMEOUT_MS);
    if (wr != 0) {
        if (wr == -2)
            kprintf("[Kernel] NVMe: controller fatal status during enable\n");
        else
            kprintf("[Kernel] NVMe: controller failed to become ready\n");
        goto fail;
    }

    /* Identify Controller: MDTS byte 77, NN at offset 516. */
    if (nvme_identify(0, NVME_CNS_CTRL) != 0) {
        kprintf("[Kernel] NVMe: identify controller failed\n");
        goto fail;
    }
    {
        const uint8_t *id = (const uint8_t *)nvme_identify_dma.virt;
        nvme_mdts = id[77];
        uint32_t nn = nvme_rd32(id + 516);
        kprintf("[Kernel] NVMe: identify controller MDTS=%u NN=%u\n",
                (unsigned)nvme_mdts, (unsigned)nn);
    }

    /* Identify Active Namespace List (CNS=2). Fall back to NSID 1. */
    uint32_t nsids[NVME_MAX_NAMESPACES];
    uint32_t nsid_count = 0;
    int list_ok = 0;
    if (nvme_identify(0, NVME_CNS_NS_LIST) == 0) {
        const uint8_t *list = (const uint8_t *)nvme_identify_dma.virt;
        uint32_t count = 0;
        for (uint32_t i = 0; i < (NVME_DMA_PAGE / 4u) &&
                             count < NVME_MAX_NAMESPACES; i++) {
            uint32_t v = nvme_rd32(list + i * 4u);
            if (v == 0 || v == 0xFFFFFFFFu)
                break;
            nsids[count++] = v;
        }
        if (count > 0) {
            nsid_count = count;
            list_ok = 1;
        }
    }
    if (!list_ok) {
        kprintf("[Kernel] NVMe: namespace list failed, trying NSID 1\n");
        nsids[0] = 1;
        nsid_count = 1;
    }

    /* Identify each active namespace. */
    for (uint32_t i = 0; i < nsid_count &&
                         nvme_ns_count < NVME_MAX_NAMESPACES; i++) {
        uint32_t nsid = nsids[i];
        if (nsid == 0 || nsid == 0xFFFFFFFFu)
            continue;
        if (nvme_identify(nsid, NVME_CNS_NS) != 0) {
            kprintf("[Kernel] NVMe: identify namespace %u failed\n",
                    (unsigned)nsid);
            continue;
        }
        const uint8_t *ns_data = (const uint8_t *)nvme_identify_dma.virt;
        uint64_t nsze = nvme_rd64(ns_data);
        uint8_t flbas = ns_data[26];
        uint32_t fmt = (uint32_t)(flbas & 0x0Fu);
        uint32_t lbaf = nvme_rd32(ns_data + 128u + fmt * 4u);
        uint32_t lbads = (lbaf >> 16) & 0xFFu;

        if (nsze == 0) {
            kprintf("[Kernel] NVMe: namespace %u has zero size, skipping\n",
                    (unsigned)nsid);
            continue;
        }
        if (lbads < 9u || lbads > 12u) {
            kprintf("[Kernel] NVMe: namespace %u unsupported LBADS=%u\n",
                    (unsigned)nsid, (unsigned)lbads);
            continue;
        }

        uint32_t sector_size = 1u << lbads;
        nvme_ns_t *st = &nvme_namespaces[nvme_ns_count];
        kmemset(st, 0, sizeof(*st));
        st->nsid = nsid;
        st->nsze = nsze;
        st->lbads = lbads;
        st->sector_size = sector_size;
        st->valid = true;
        nvme_ns_count++;
        kprintf("[Kernel] NVMe: namespace %u: %llu sectors x %u bytes\n",
                (unsigned)nsid, (unsigned long long)nsze,
                (unsigned)sector_size);
    }

    /* Create I/O completion queue (qid 1), then submission queue (qid 1). */
    if (nvme_create_io_cq(1, nvme_qsize, nvme_io_q.cq.phys) != 0) {
        kprintf("[Kernel] NVMe: create I/O CQ failed\n");
        goto fail;
    }
    if (nvme_create_io_sq(1, nvme_qsize, 1, nvme_io_q.sq.phys) != 0) {
        kprintf("[Kernel] NVMe: create I/O SQ failed\n");
        goto fail;
    }
    kprintf("[Kernel] NVMe: queues ready (qsize=%u)\n", (unsigned)nvme_qsize);

    nvme_ready = 1;
    kprintf("[Kernel] NVMe: initialized (%u namespace(s))\n",
            (unsigned)nvme_ns_count);
    return;

fail:
    if (ctrl_enabled && nvme_mmio_virt) {
        nvme_write32(NVME_REG_CC, 0);
        (void)nvme_wait_csts(NVME_CSTS_RDY, 0, NVME_CTRL_TIMEOUT_MS);
    }
    nvme_release_dma();
    nvme_ready = 0;
    nvme_ns_count = 0;
    nvme_mmio_virt = 0;
    nvme_qsize = 0;
    nvme_mdts = 0;
    kmemset(nvme_namespaces, 0, sizeof(nvme_namespaces));
}

int nvme_available(void) {
    return nvme_ready;
}

/* ------------------------------------------------------------------ */
/* Block I/O                                                          */
/* ------------------------------------------------------------------ */
int nvme_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf,
                      uint16_t count) {
    if (!nvme_ready || !buf || count == 0)
        return -1;

    nvme_ns_t *ns = nvme_ns_from_dev(dev);
    if (!ns || !ns->valid || ns->sector_size == 0)
        return -1;
    if (lba >= ns->nsze || (uint64_t)count > (ns->nsze - lba))
        return -1;

    uint32_t max_chunk = nvme_max_chunk_sectors(ns->sector_size);
    if (max_chunk == 0)
        return -1;

    int result = 0;
    blk_spin_lock(&nvme_lock);
    uint64_t cur_lba = lba;
    uint32_t remaining = count;
    size_t offset = 0;

    while (remaining > 0) {
        uint32_t chunk = remaining > max_chunk ? max_chunk : remaining;
        uint32_t bytes = chunk * ns->sector_size;
        nvme_sqe_t cmd;
        kmemset(&cmd, 0, sizeof(cmd));
        cmd.cdw0 = NVME_CMD_READ;
        cmd.nsid = ns->nsid;
        if (nvme_setup_prps(&cmd, nvme_bounce_dma.phys, bytes) != 0) {
            result = -1;
            break;
        }
        cmd.cdw10 = (uint32_t)cur_lba;
        cmd.cdw11 = (uint32_t)(cur_lba >> 32);
        cmd.cdw12 = (chunk - 1u) & 0xFFFFu;
        nvme_mb();
        if (nvme_io_submit(&cmd) != 0) {
            result = -1;
            break;
        }
        kmemcpy(buf + offset, nvme_bounce_dma.virt, bytes);
        cur_lba += chunk;
        offset += bytes;
        remaining -= chunk;
    }

    blk_spin_unlock(&nvme_lock);
    return result;
}

int nvme_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf,
                       uint16_t count) {
    if (!nvme_ready || !buf || count == 0)
        return -1;

    nvme_ns_t *ns = nvme_ns_from_dev(dev);
    if (!ns || !ns->valid || ns->sector_size == 0)
        return -1;
    if (lba >= ns->nsze || (uint64_t)count > (ns->nsze - lba))
        return -1;

    uint32_t max_chunk = nvme_max_chunk_sectors(ns->sector_size);
    if (max_chunk == 0)
        return -1;

    int result = 0;
    blk_spin_lock(&nvme_lock);
    uint64_t cur_lba = lba;
    uint32_t remaining = count;
    size_t offset = 0;

    while (remaining > 0) {
        uint32_t chunk = remaining > max_chunk ? max_chunk : remaining;
        uint32_t bytes = chunk * ns->sector_size;
        kmemcpy(nvme_bounce_dma.virt, buf + offset, bytes);

        nvme_sqe_t cmd;
        kmemset(&cmd, 0, sizeof(cmd));
        cmd.cdw0 = NVME_CMD_WRITE;
        cmd.nsid = ns->nsid;
        if (nvme_setup_prps(&cmd, nvme_bounce_dma.phys, bytes) != 0) {
            result = -1;
            break;
        }
        cmd.cdw10 = (uint32_t)cur_lba;
        cmd.cdw11 = (uint32_t)(cur_lba >> 32);
        cmd.cdw12 = (chunk - 1u) & 0xFFFFu;
        nvme_mb();
        if (nvme_io_submit(&cmd) != 0) {
            result = -1;
            break;
        }
        cur_lba += chunk;
        offset += bytes;
        remaining -= chunk;
    }

    blk_spin_unlock(&nvme_lock);
    return result;
}

int nvme_flush_cache(blk_device_t *dev) {
    if (!nvme_ready)
        return -1;

    nvme_ns_t *ns = nvme_ns_from_dev(dev);
    if (!ns || !ns->valid)
        return -1;

    nvme_sqe_t cmd;
    kmemset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVME_CMD_FLUSH;
    cmd.nsid = ns->nsid;

    blk_spin_lock(&nvme_lock);
    int r = nvme_io_submit(&cmd);
    blk_spin_unlock(&nvme_lock);
    return r;
}

/* ------------------------------------------------------------------ */
/* Block device registration                                          */
/* ------------------------------------------------------------------ */
static uint64_t nvme_dev_get_capacity(blk_device_t *dev) {
    nvme_ns_t *ns = nvme_ns_from_dev(dev);
    return ns ? ns->nsze : 0;
}

static uint32_t nvme_dev_get_sector_size(blk_device_t *dev) {
    nvme_ns_t *ns = nvme_ns_from_dev(dev);
    return ns ? ns->sector_size : 0;
}

void nvme_register_devices(void) {
    if (!nvme_ready || nvme_ns_count == 0 || nvme_devices_registered)
        return;

    static const blk_ops_t nvme_ops = {
        .read_sectors   = nvme_read_sectors,
        .write_sectors  = nvme_write_sectors,
        .flush          = nvme_flush_cache,
        .get_capacity   = nvme_dev_get_capacity,
        .get_sector_size = nvme_dev_get_sector_size,
    };

    for (uint32_t i = 0; i < nvme_ns_count && i < NVME_MAX_NAMESPACES; i++) {
        nvme_ns_t *ns = &nvme_namespaces[i];
        if (!ns->valid)
            continue;

        blk_device_t *bd = &nvme_blk_devs[i];
        kmemset(bd, 0, sizeof(*bd));
        ksnprintf(bd->name, sizeof(bd->name), "nvme0n%u", (unsigned)ns->nsid);
        bd->type = BLK_TYPE_NVME;
        bd->port = (uint8_t)ns->nsid;
        bd->sector_size_shift = (uint8_t)ns->lbads;
        bd->sector_size = ns->sector_size;
        bd->sector_count = ns->nsze;
        bd->driver_data = ns;
        bd->ops = &nvme_ops;

        if (blk_register(bd) < 0) {
            kprintf("[Kernel] NVMe: failed to register %s\n", bd->name);
        }
    }
    nvme_devices_registered = 1;
}
