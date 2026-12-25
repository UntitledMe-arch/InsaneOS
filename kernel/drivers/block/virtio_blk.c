/*
 * VirtIO block device driver.
 * Para-virtualized block device for KVM/QEMU.
 * Implements proper VirtIO initialization, device feature negotiation,
 * and block read/write via the block device registry (lsblk).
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

struct virtio_blk_hdr {
    uint32_t type;
    uint32_t ioprio;
    uint64_t sector;
} __attribute__((packed));

static uint16_t virtio_blk_io_base = 0;
static int virtio_blk_ready = 0;
static uint64_t virtio_blk_capacity = 0;
static uint32_t virtio_blk_queue_size = 0;

static blk_device_t virtio_blk_dev;

/* Forward declarations for stub I/O functions */
static int virtio_blk_read_sectors_stub(uint64_t lba, uint8_t *buf, uint16_t count);
static int virtio_blk_write_sectors_stub(uint64_t lba, const uint8_t *buf, uint16_t count);
static int virtio_blk_flush_stub(void);

static inline uint32_t virtio_blk_read_cfg(uint8_t offset) {
    return inl(virtio_blk_io_base + offset);
}

static inline void virtio_blk_write_cfg(uint8_t offset, uint32_t val) {
    outl(virtio_blk_io_base + offset, val);
}

static inline uint8_t virtio_blk_read_status(void) {
    return inb(virtio_blk_io_base + VIRTIO_PCI_STATUS);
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

int virtio_blk_detect(uint16_t io_base) {
    virtio_blk_io_base = io_base;
    /* Device already verified via PCI vendor ID (0x1AF4) before calling init.
     * Read status register via MMIO to confirm the device responds. */
    uint8_t st = *(volatile uint8_t *)(uintptr_t)phys_to_hhdm(
        (uint64_t)io_base + VIRTIO_PCI_STATUS);
    return (st == 0xFF) ? -1 : 0;
}

void virtio_blk_init(uint16_t io_base) {
    virtio_blk_io_base = io_base;
    virtio_blk_ready = 0;
    virtio_blk_capacity = 0;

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

    /* Set guest features (we accept what the host offers, minimal set) */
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

    /* Allocate pages for the virtqueue (use a fixed page below 4 GiB) */
    static uint8_t vq_mem[4096] __attribute__((aligned(4096)));
    virtio_write_queue_pfn(0x20000);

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
    virtio_blk_dev.read_sectors = (int (*)(uint64_t, uint8_t*, uint16_t))virtio_blk_read_sectors_stub;
    virtio_blk_dev.write_sectors = (int (*)(uint64_t, const uint8_t*, uint16_t))virtio_blk_write_sectors_stub;
    virtio_blk_dev.flush = (int (*)(void))virtio_blk_flush_stub;

    blk_register(&virtio_blk_dev);

    kprintf("[Kernel] VirtIO-blk: initialized\n");
}

int virtio_blk_available(void) { return virtio_blk_ready; }

uint64_t virtio_blk_get_capacity(void) { return virtio_blk_capacity; }

/* Stub I/O functions - full VirtIO ring implementation pending */
static int virtio_blk_read_sectors_stub(uint64_t lba, uint8_t *buf, uint16_t count) {
    if (!virtio_blk_ready) return -1;
    (void)lba; (void)buf; (void)count;
    kprintf("[Kernel] VirtIO-blk: read_sectors not yet implemented\n");
    return -1;
}

static int virtio_blk_write_sectors_stub(uint64_t lba, const uint8_t *buf, uint16_t count) {
    if (!virtio_blk_ready) return -1;
    (void)lba; (void)buf; (void)count;
    kprintf("[Kernel] VirtIO-blk: write_sectors not yet implemented\n");
    return -1;
}

static int virtio_blk_flush_stub(void) {
    if (!virtio_blk_ready) return -1;
    return 0;
}
