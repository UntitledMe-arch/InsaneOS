/*
 * VirtIO block device driver.
 * Para-virtualized block device for KVM/QEMU.
 * Implements proper VirtIO initialization, feature negotiation,
 * virtqueue-based read/write with bounce buffers, and registration.
 */
#include "kernel.h"
#include "block.h"

/* VirtIO PCI capability offsets */
#define VIRTIO_PCI_CAP_PCI_CFG      0
#define VIRTIO_PCI_CAP_NOTIFY       2
#define VIRTIO_PCI_CAP_ISR          3
#define VIRTIO_PCI_CAP_DEVICE       4
#define VIRTIO_PCI_CAP_PCI_CFG_V2   1

/* VirtIO device registers (offset from legacy IO BAR / modern capability) */
#define VIRTIO_PCI_HOST_FEATURES   0
#define VIRTIO_PCI_GUEST_FEATURES  4
#define VIRTIO_PCI_QUEUE_PFN       8
#define VIRTIO_PCI_QUEUE_SIZE      12
#define VIRTIO_PCI_QUEUE_SELECT    14
#define VIRTIO_PCI_QUEUE_NOTIFY    16
#define VIRTIO_PCI_STATUS          18
#define VIRTIO_PCI_ISR             19
/* Legacy virtio-pci device config space begins at offset 0x14 from the BAR. */
#define VIRTIO_PCI_CONFIG          0x14

/* Device status bits */
#define VIRTIO_STATUS_ACKNOWLEDGE  1
#define VIRTIO_STATUS_DRIVER       2
#define VIRTIO_STATUS_DRIVER_OK    4
#define VIRTIO_STATUS_FEATURES_OK  8

/* VirtIO block registers (offsets within device config space) */
#define VIRTIO_BLK_CFG_CAPACITY  0
#define VIRTIO_BLK_CFG_SIZE_MAX  8
#define VIRTIO_BLK_CFG_SEG_MAX   12
#define VIRTIO_BLK_CFG_GEOMETRY  16

#define VIRTIO_BLK_T_IN   0
#define VIRTIO_BLK_T_OUT  1
#define VIRTIO_BLK_T_FLUSH 4

/* VirtIO ring descriptor flags */
#define VIRTQ_DESC_F_NEXT   1
#define VIRTQ_DESC_F_WRITE  2
#define VIRTQ_DESC_F_INDIRECT 4

/* VirtIO block header */
struct virtio_blk_hdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
} __attribute__((packed));

/* Virtqueue descriptor */
struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

/* Virtqueue available ring */
struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed));

/* Virtqueue used ring */
struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct {
        uint32_t id;
        uint32_t len;
    } ring[];
} __attribute__((packed));

static uint16_t virtio_blk_io_base = 0;
static int virtio_blk_ready = 0;
static uint64_t virtio_blk_capacity = 0;
static uint32_t virtio_blk_queue_size = 0;
static uint32_t virtio_blk_avail_idx = 0;
static uint32_t virtio_blk_used_idx = 0;

/* Virtqueue, header/status and data bounce buffer use static,
 * physically-contiguous kernel memory. QEMU's legacy virtio-pci reads the
 * queue PFN and the descriptor addresses from these. */
static uint8_t vq_mem[16384] __attribute__((aligned(4096)));  /* desc + avail + used */
static uint8_t vq_hdr_and_status[256] __attribute__((aligned(4096))); /* hdr+status */
static uint8_t vq_bounce_buf[4096 * 256] __attribute__((aligned(4096))); /* max 256 sectors */

static blk_device_t virtio_blk_dev;

/* Forward declarations */
int virtio_blk_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int virtio_blk_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int virtio_blk_flush(blk_device_t *dev);

static inline uint32_t virtio_blk_read_cfg(uint8_t offset) {
    return inl(virtio_blk_io_base + offset);
}

static inline void virtio_blk_write_cfg(uint8_t offset, uint32_t val) {
    outl(virtio_blk_io_base + offset, val);
}

static inline uint8_t virtio_blk_read_status(void) {
    return *(volatile uint8_t *)(uintptr_t)(
        (uint64_t)virtio_blk_io_base + VIRTIO_PCI_STATUS);
}

static inline void virtio_blk_write_status(uint8_t val) {
    outb(virtio_blk_io_base + VIRTIO_PCI_STATUS, val);
}

static inline void virtio_select_queue(uint16_t idx) {
    outw(virtio_blk_io_base + VIRTIO_PCI_QUEUE_SELECT, idx);
}

static inline uint16_t virtio_read_queue_size(void) {
    return inw(virtio_blk_io_base + VIRTIO_PCI_QUEUE_SIZE);
}

static inline void virtio_write_queue_pfn(uint64_t pfn) {
    outl(virtio_blk_io_base + VIRTIO_PCI_QUEUE_PFN, pfn & 0xFFFFFFFF);
    outl(virtio_blk_io_base + VIRTIO_PCI_QUEUE_PFN + 4, pfn >> 32);
}

static inline void virtio_notify_queue(uint16_t idx) {
    outw(virtio_blk_io_base + VIRTIO_PCI_QUEUE_NOTIFY, idx);
}

/* Legacy virtqueue layout inside the contiguous DMA region vq_mem:
 *   desc table | avail ring | padding | used ring
 * The used ring starts at the next page boundary after the avail ring. */
static inline uint8_t *vq_buf(void) { return vq_mem; }
static inline struct vring_desc *vq_desc(void) {
    return (struct vring_desc *)vq_buf();
}
static inline size_t vq_desc_bytes(void) {
    return (size_t)virtio_blk_queue_size * sizeof(struct vring_desc);
}
static inline size_t vq_avail_offset(void) {
    return vq_desc_bytes();
}
static inline struct vring_avail *vq_avail(void) {
    return (struct vring_avail *)(vq_buf() + vq_avail_offset());
}
static inline size_t vq_avail_bytes(void) {
    return 4 + (size_t)virtio_blk_queue_size * 2; /* flags + idx + ring */
}
/* Used ring starts at the next page boundary after the avail region. */
static inline size_t vq_used_offset(void) {
    return ALIGN_UP(vq_avail_offset() + vq_avail_bytes(), 4096);
}
static inline struct vring_used *vq_used(void) {
    return (struct vring_used *)(vq_buf() + vq_used_offset());
}

int virtio_blk_detect(uint16_t io_base) {
    virtio_blk_io_base = io_base;
    uint8_t st = virtio_blk_read_status();
    return (st == 0xFF) ? -1 : 0;
}

void virtio_blk_init(uint16_t io_base) {
    virtio_blk_io_base = io_base;
    virtio_blk_ready = 0;
    virtio_blk_capacity = 0;
    virtio_blk_avail_idx = 0;
    virtio_blk_used_idx = 0;

    if (virtio_blk_detect(io_base) != 0) {
        virtio_blk_ready = 0;
        kprintf("[Kernel] VirtIO-blk: not a VirtIO device\n");
        return;
    }

    /* Reset device */
    virtio_blk_write_status(0);

    /* Acknowledge */
    virtio_blk_write_status(VIRTIO_STATUS_ACKNOWLEDGE);

    /* Driver */
    virtio_blk_write_status(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    /* Read device features and negotiate */
    uint32_t host_features = virtio_blk_read_cfg(VIRTIO_PCI_HOST_FEATURES);
    kprintf("[Kernel] VirtIO-blk: host features=0x%08X\n", host_features);

    /* Legacy queue path: negotiate no optional features (this driver does
     * not implement EVENT_IDX, INDIRECT_DESC or ANY_LAYOUT semantics). */
    virtio_blk_write_cfg(VIRTIO_PCI_GUEST_FEATURES, 0);

    /* Read capacity (64-bit, little-endian), at config offset 0. */
    uint32_t cap_lo = virtio_blk_read_cfg(VIRTIO_PCI_CONFIG + VIRTIO_BLK_CFG_CAPACITY);
    uint32_t cap_hi = virtio_blk_read_cfg(VIRTIO_PCI_CONFIG + VIRTIO_BLK_CFG_CAPACITY + 4);
    virtio_blk_capacity = ((uint64_t)cap_hi << 32) | cap_lo;
    kprintf("[Kernel] VirtIO-blk: capacity=%llu sectors\n",
            (unsigned long long)virtio_blk_capacity);

    /* Setup queue 0 */
    virtio_select_queue(0);
    virtio_blk_queue_size = virtio_read_queue_size();
    if (virtio_blk_queue_size == 0 || virtio_blk_queue_size > 256)
        virtio_blk_queue_size = 256;

    /* Clear the static virtqueue/header/bounce memory. */
    kmemset(vq_mem, 0, sizeof(vq_mem));
    kmemset(vq_hdr_and_status, 0, sizeof(vq_hdr_and_status));
    kmemset(vq_bounce_buf, 0, sizeof(vq_bounce_buf));

    /* Give the device the physical address of the (static) virtqueue. */
    uint64_t vq_phys = blk_virt_to_phys(vq_mem);
    virtio_write_queue_pfn(vq_phys / 4096);
    kprintf("[Kernel] VirtIO-blk: vq_phys=%llx qsize=%u\n",
            (unsigned long long)vq_phys, virtio_blk_queue_size);

    /* Mark driver OK */
    virtio_blk_write_status(VIRTIO_STATUS_DRIVER_OK);

    virtio_blk_ready = 1;

    /* Register with block device registry */
    blk_device_t *bd = &virtio_blk_dev;
    kmemset(bd, 0, sizeof(*bd));
    kstrncpy(bd->name, "vda", sizeof(bd->name));
    bd->type = BLK_TYPE_VIRTIO;
    bd->port = 0;
    bd->sector_size_shift = 9;
    bd->sector_count = virtio_blk_capacity;

    static const blk_ops_t virtio_ops = {
        .read_sectors  = virtio_blk_read_sectors,
        .write_sectors = virtio_blk_write_sectors,
        .flush         = virtio_blk_flush,
        .get_capacity  = NULL,
        .get_sector_size = NULL,
    };
    bd->ops = &virtio_ops;

    blk_register(bd);

    kprintf("[Kernel] VirtIO-blk: initialized\n");
}

int virtio_blk_available(void) { return virtio_blk_ready; }

uint64_t virtio_blk_get_capacity(void) { return virtio_blk_capacity; }

/* Submit a single I/O request to the virtqueue using bounce buffers */
static int virtio_blk_submit(uint8_t type, uint64_t lba, uint8_t *user_buf, uint16_t count, int is_write) {
    if (!virtio_blk_ready) return -1;
    if (count == 0 || count > 256) return -1;

    struct vring_desc *desc = vq_desc();
    struct vring_avail *avail = vq_avail();
    struct vring_used *used = vq_used();

    uint32_t qsize = virtio_blk_queue_size;
    if (qsize == 0) {
        /* Defensive: queue_size can be corrupted by adjacent 32-bit stores
         * to virtio_blk_avail_idx if the compiler packs them together. */
        kprintf("[Kernel] VirtIO-blk: queue_size is 0, resetting to 256\n");
        qsize = 256;
        virtio_blk_queue_size = 256;
    }
    uint32_t head_idx = virtio_blk_avail_idx % qsize;
    uint32_t next1 = (head_idx + 1) % qsize;
    uint32_t next2 = (head_idx + 2) % qsize;

    /* For write: copy userspace data to bounce buffer */
    if (is_write && user_buf) {
        kmemcpy(vq_bounce_buf, (void *)(uintptr_t)user_buf, (size_t)count * 512);
    }

    /* Build header in the static header/status page */
    struct virtio_blk_hdr *hdr = (struct virtio_blk_hdr *)vq_hdr_and_status;
    hdr->type = type;
    hdr->ioprio = 0;
    hdr->sector = lba;

    /* Status byte after header */
    uint8_t *status_byte = vq_hdr_and_status + sizeof(struct virtio_blk_hdr);
    *status_byte = 0;

    /* Physical addresses for DMA */
    uint64_t hdr_phys  = blk_virt_to_phys(vq_hdr_and_status);
    uint64_t status_phys = blk_virt_to_phys(status_byte);
    uint64_t data_phys   = blk_virt_to_phys(vq_bounce_buf);

    /* Descriptor 0: header (read-only by device) */
    desc[head_idx].addr = hdr_phys;
    desc[head_idx].len = sizeof(struct virtio_blk_hdr);
    desc[head_idx].flags = VIRTQ_DESC_F_NEXT;
    desc[head_idx].next = next1;

    /* Descriptor 1: data (must also chain to the status descriptor) */
    desc[next1].addr = data_phys;
    desc[next1].len = (uint32_t)count * 512;
    if (type == VIRTIO_BLK_T_IN) {
        /* Device writes to buffer (read from device) */
        desc[next1].flags = VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE;
    } else {
        /* Device reads from buffer (write to device) */
        desc[next1].flags = VIRTQ_DESC_F_NEXT;
    }
    desc[next1].next = next2;

    /* Descriptor 2: status (write-only by device) */
    desc[next2].addr = status_phys;
    desc[next2].len = 1;
    desc[next2].flags = VIRTQ_DESC_F_WRITE;
    desc[next2].next = 0;

    /* Add to available ring */
    avail->ring[virtio_blk_avail_idx % qsize] = head_idx;
    /* Memory barrier: make the ring entry visible before publishing idx. */
    __asm__ volatile ("" ::: "memory");
    avail->idx = virtio_blk_avail_idx + 1;
    __asm__ volatile ("" ::: "memory");
    virtio_blk_avail_idx++;

    /* Notify device */
    virtio_notify_queue(0);

    /* Wait for completion */
    for (volatile int i = 0; i < 1000000; i++) {
        __asm__ volatile ("" ::: "memory");
        if (used->idx != (uint16_t)virtio_blk_used_idx) {
            virtio_blk_used_idx++;
            /* Ensure device writes are visible before reading status/data. */
            __asm__ volatile ("mfence" ::: "memory");

            /* Check status byte */
            uint8_t status = *status_byte;

            if (status != 0) {
                kprintf("[Kernel] VirtIO-blk: I/O error status=%u\n", status);
                return -1;
            }

            /* For read: copy data from bounce buffer to userspace */
            if (!is_write && user_buf) {
                kmemcpy((void *)(uintptr_t)user_buf, vq_bounce_buf,
                        (size_t)count * 512);
            }
            return 0;
        }
    }

    kprintf("[Kernel] VirtIO-blk: I/O timeout (used->idx=%u avail=%u status=%u)\n",
            used->idx, virtio_blk_avail_idx, *status_byte);
    return -1;
}

int virtio_blk_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count) {
    (void)dev;
    kprintf("[Kernel] VirtIO-blk: read_sectors lba=%llu count=%u buf=%p\n",
            lba, count, (void*)buf);
    return virtio_blk_submit(VIRTIO_BLK_T_IN, lba, buf, count, 0);
}

int virtio_blk_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count) {
    (void)dev;
    return virtio_blk_submit(VIRTIO_BLK_T_OUT, lba, (uint8_t *)(uintptr_t)buf, count, 1);
}

int virtio_blk_flush(blk_device_t *dev) {
    (void)dev;
    if (!virtio_blk_ready) return -1;
    return virtio_blk_submit(VIRTIO_BLK_T_FLUSH, 0, NULL, 0, 0);
}
