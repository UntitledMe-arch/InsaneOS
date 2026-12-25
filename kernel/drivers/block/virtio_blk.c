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

/* VirtIO device registers (offset from device capability) */
#define VIRTIO_PCI_HOST_FEATURES   0
#define VIRTIO_PCI_GUEST_FEATURES  4
#define VIRTIO_PCI_QUEUE_PFN       8
#define VIRTIO_PCI_QUEUE_SIZE      12
#define VIRTIO_PCI_QUEUE_SELECT    14
#define VIRTIO_PCI_QUEUE_NOTIFY    16
#define VIRTIO_PCI_STATUS          18
#define VIRTIO_PCI_ISR             19

/* Device status bits */
#define VIRTIO_STATUS_ACKNOWLEDGE  1
#define VIRTIO_STATUS_DRIVER       2
#define VIRTIO_STATUS_DRIVER_OK    4
#define VIRTIO_STATUS_FEATURES_OK  8

/* VirtIO block registers */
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
static uint16_t virtio_blk_avail_idx = 0;
static uint16_t virtio_blk_used_idx = 0;

/* Virtqueue memory - must be in lower 4 GiB for DMA */
static uint8_t vq_mem[8192] __attribute__((aligned(4096)));
static uint8_t vq_bounce_buf[4096 * 256] __attribute__((aligned(4096))); /* max 256 sectors */
static uint8_t vq_hdr_and_status[256] __attribute__((aligned(4096)));

static blk_device_t virtio_blk_dev;

/* Forward declarations */
int virtio_blk_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count);
int virtio_blk_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count);
int virtio_blk_flush(void);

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

static inline struct vring_desc *vq_desc(void) {
    return (struct vring_desc *)vq_mem;
}
static inline struct vring_avail *vq_avail(void) {
    return (struct vring_avail *)(vq_mem + 4096);
}
static inline struct vring_used *vq_used(void) {
    return (struct vring_used *)(vq_mem + 8192);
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

    /* Set guest features */
    virtio_blk_write_cfg(VIRTIO_PCI_GUEST_FEATURES, host_features & 0xFFFFFFFF);

    /* Read capacity (64-bit, little-endian) */
    uint32_t cap_lo = virtio_blk_read_cfg(VIRTIO_BLK_CFG_CAPACITY);
    uint32_t cap_hi = virtio_blk_read_cfg(VIRTIO_BLK_CFG_CAPACITY + 4);
    virtio_blk_capacity = ((uint64_t)cap_hi << 32) | cap_lo;
    kprintf("[Kernel] VirtIO-blk: capacity=%llu sectors\n",
            (unsigned long long)virtio_blk_capacity);

    /* Setup queue 0 */
    virtio_select_queue(0);
    virtio_blk_queue_size = virtio_read_queue_size();
    if (virtio_blk_queue_size == 0 || virtio_blk_queue_size > 256)
        virtio_blk_queue_size = 256;

    /* Clear virtqueue memory */
    kmemset(vq_mem, 0, sizeof(vq_mem));
    kmemset(vq_hdr_and_status, 0, sizeof(vq_hdr_and_status));

    /* Get physical address of virtqueue for the device */
    uint64_t vq_phys = hhdm_to_phys(vq_mem);
    virtio_write_queue_pfn(vq_phys / 4096);

    /* Mark driver OK */
    virtio_blk_write_status(VIRTIO_STATUS_DRIVER_OK);

    virtio_blk_ready = 1;

    /* Register with block device registry */
    kmemset(&virtio_blk_dev, 0, sizeof(virtio_blk_dev));
    kstrncpy(virtio_blk_dev.name, "vda", sizeof(virtio_blk_dev.name));
    virtio_blk_dev.type = BLK_TYPE_VIRTIO;
    virtio_blk_dev.port = 0;
    virtio_blk_dev.sector_size_shift = 9;
    virtio_blk_dev.sector_count = virtio_blk_capacity;
    virtio_blk_dev.read_sectors = virtio_blk_read_sectors;
    virtio_blk_dev.write_sectors = virtio_blk_write_sectors;
    virtio_blk_dev.flush = virtio_blk_flush;

    blk_register(&virtio_blk_dev);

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

    uint16_t head_idx = virtio_blk_avail_idx % virtio_blk_queue_size;

    /* For write: copy userspace data to bounce buffer */
    if (is_write && user_buf) {
        kmemcpy(vq_bounce_buf, (void *)(uintptr_t)user_buf, (size_t)count * 512);
    }

    /* Build header in vq_hdr_and_status */
    struct virtio_blk_hdr *hdr = (struct virtio_blk_hdr *)vq_hdr_and_status;
    hdr->type = type;
    hdr->ioprio = 0;
    hdr->sector = lba;

    /* Status byte after header */
    uint8_t *status_byte = vq_hdr_and_status + sizeof(struct virtio_blk_hdr);
    *status_byte = 0;

    /* Physical addresses for DMA */
    uint64_t hdr_phys = hhdm_to_phys(vq_hdr_and_status);
    uint64_t status_phys = hhdm_to_phys(status_byte);
    uint64_t data_phys = hhdm_to_phys(vq_bounce_buf);

    /* Descriptor 0: header (read-only by device) */
    desc[head_idx].addr = hdr_phys;
    desc[head_idx].len = sizeof(struct virtio_blk_hdr);
    desc[head_idx].flags = VIRTQ_DESC_F_NEXT;
    desc[head_idx].next = head_idx + 1;

    /* Descriptor 1: data */
    desc[head_idx + 1].addr = data_phys;
    desc[head_idx + 1].len = (uint32_t)count * 512;
    if (type == VIRTIO_BLK_T_IN) {
        /* Device writes to buffer */
        desc[head_idx + 1].flags = 0;
    } else {
        /* Device reads from buffer */
        desc[head_idx + 1].flags = VIRTQ_DESC_F_WRITE;
    }
    desc[head_idx + 1].next = head_idx + 2;

    /* Descriptor 2: status (write-only by device) */
    desc[head_idx + 2].addr = status_phys;
    desc[head_idx + 2].len = 1;
    desc[head_idx + 2].flags = VIRTQ_DESC_F_WRITE;
    desc[head_idx + 2].next = 0;

    /* Add to available ring */
    avail->ring[virtio_blk_avail_idx % virtio_blk_queue_size] = head_idx;
    virtio_blk_avail_idx++;

    /* Memory barrier */
    __asm__ volatile ("" ::: "memory");

    /* Notify device */
    virtio_notify_queue(0);

    /* Wait for completion */
    for (volatile int i = 0; i < 1000000; i++) {
        __asm__ volatile ("" ::: "memory");
        if (used->idx != virtio_blk_used_idx) {
            virtio_blk_used_idx++;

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

    kprintf("[Kernel] VirtIO-blk: I/O timeout\n");
    return -1;
}

int virtio_blk_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count) {
    return virtio_blk_submit(VIRTIO_BLK_T_IN, lba, buf, count, 0);
}

int virtio_blk_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count) {
    return virtio_blk_submit(VIRTIO_BLK_T_OUT, lba, (uint8_t *)(uintptr_t)buf, count, 1);
}

int virtio_blk_flush(void) {
    if (!virtio_blk_ready) return -1;
    return virtio_blk_submit(VIRTIO_BLK_T_FLUSH, 0, NULL, 0, 0);
}
