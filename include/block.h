#ifndef INSANEOS_BLOCK_H
#define INSANEOS_BLOCK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Block device types */
#define BLK_TYPE_ATA     1
#define BLK_TYPE_AHCI    2
#define BLK_TYPE_NVME    3
#define BLK_TYPE_VIRTIO  4
#define BLK_TYPE_SDMMC   5

/* Maximum number of registered block devices */
#define BLK_MAX_DEVICES  64
#define BLK_MAX_PARTITIONS 16

/* I/O direction */
#define BLK_READ  0
#define BLK_WRITE 1

/* Simple ticket spinlock for drivers to protect device state. */
typedef struct {
    volatile uint32_t lock;
} blk_spinlock_t;

static inline void blk_spin_lock(blk_spinlock_t *lk) {
    __asm__ volatile ("1:\n"
                      "xchg %0, %1\n"
                      "test %0, %0\n"
                      "jnz 1b"
                      : "+r"(lk->lock) : "m"(lk->lock) : "memory");
    __asm__ volatile ("" ::: "memory");
}
static inline void blk_spin_unlock(blk_spinlock_t *lk) {
    __asm__ volatile ("" ::: "memory");
    lk->lock = 0;
}

/* Forward declaration */
struct blk_device;
typedef struct blk_device blk_device_t;

/* Block I/O request used by drivers for queued/asynchronous I/O. */
typedef struct blk_request {
    struct blk_device *dev;
    uint64_t lba;          /* starting LBA (absolute, incl. partition offset) */
    uint16_t count;        /* sector count */
    uint8_t  dir;          /* BLK_READ / BLK_WRITE */
    uint8_t  *buf;         /* data buffer (must be DMA-safe) */
    int      status;       /* 0 = success, <0 = error */
    bool     done;         /* set by driver when complete */
    void     *driver_data; /* driver private */
} blk_request_t;

/* Block device operations. Each driver fills this in. */
typedef struct blk_ops {
    int  (*read_sectors)(struct blk_device *dev, uint64_t lba,
                         uint8_t *buf, uint16_t count);
    int  (*write_sectors)(struct blk_device *dev, uint64_t lba,
                          const uint8_t *buf, uint16_t count);
    int  (*flush)(struct blk_device *dev);
    uint64_t (*get_capacity)(struct blk_device *dev); /* sectors */
    uint32_t (*get_sector_size)(struct blk_device *dev);
} blk_ops_t;

/* A registered block device (whole disk or partition). */
struct blk_device {
    char name[32];          /* e.g. "sda", "nvme0n1", "vda", "mmcblk0", "sda1" */
    uint8_t type;           /* BLK_TYPE_* */
    uint8_t port;           /* port/controller index */
    uint8_t sector_size_shift; /* log2(sector size), usually 9 (512) */
    uint32_t sector_size;   /* bytes */
    uint64_t sector_count;  /* total sectors (of this device/partition) */

    const blk_ops_t *ops;
    void *driver_data;      /* driver private state */

    blk_spinlock_t lock;
    volatile uint32_t refcount;

    /* Partition info */
    struct blk_device *parent;   /* NULL for whole-disk devices */
    uint64_t part_start_lba;     /* offset into parent, in sectors */
    uint64_t part_sector_count;  /* partition size in sectors */
    bool is_partition;
    bool partitions_scanned;     /* whole disk already scanned */
};

/* Register a block device. Returns index on success, -1 on failure. */
int blk_register(struct blk_device *dev);

/* Look up a block device by name. Returns index or -1. */
int blk_find(const char *name);

/* Get pointer to a registered device by index. */
struct blk_device *blk_get(int idx);

/* Number of registered block devices. */
int blk_count(void);

/* Read / write / flush sectors from a device by name (synchronous). */
int blk_read(const char *name, uint64_t lba, uint8_t *buf, uint16_t count);
int blk_write(const char *name, uint64_t lba, const uint8_t *buf, uint16_t count);
int blk_flush(const char *name);

/* Low-level synchronous submit against a device pointer. */
int blk_submit(struct blk_device *dev, uint64_t lba, uint8_t *buf,
               uint16_t count, int dir);

/* Reference counting, so a device cannot vanish mid-I/O. */
struct blk_device *blk_device_get(struct blk_device *dev);
void blk_device_put(struct blk_device *dev);

/* Scan a whole-disk device for MBR/GPT partitions and register them. */
int blk_scan_partitions(struct blk_device *dev);

/* Scan every unpartitioned whole-disk device once. Safe to call after all
 * storage drivers have registered their devices. */
void blk_scan_all_partitions(void);

/* DMA-safe buffer allocator (pages via PMM). Returns virtual + physical addr. */
typedef struct {
    void *virt;
    uint64_t phys;
    size_t size;
} blk_dma_t;

int blk_dma_alloc(size_t bytes, blk_dma_t *out);
void blk_dma_free(blk_dma_t *dma);

/* Translate a kernel virtual address to its physical address for DMA.
 * Kernel static buffers live at KERNEL_VMA, not in the HHDM range, so
 * hhdm_to_phys() is incorrect for them; this walks the page tables. */
uint64_t blk_virt_to_phys(void *ptr);

#endif /* INSANEOS_BLOCK_H */
