#ifndef INSANEOS_BLOCK_H
#define INSANEOS_BLOCK_H

#include <stdint.h>
#include <stddef.h>

/* Block device types */
#define BLK_TYPE_ATA     1
#define BLK_TYPE_AHCI    2
#define BLK_TYPE_NVME    3
#define BLK_TYPE_VIRTIO  4
#define BLK_TYPE_SDMMC   5

/* Maximum number of registered block devices */
#define BLK_MAX_DEVICES  16

typedef struct {
    char name[32];       /* e.g. "sda", "nvme0n1", "vda", "mmcblk0" */
    uint8_t type;        /* BLK_TYPE_* */
    uint8_t port;        /* port/controller index */
    uint8_t sector_size_shift; /* log2(sector size), usually 9 (512) */
    uint64_t sector_count;     /* total sectors */
    int (*read_sectors)(uint64_t lba, uint8_t *buf, uint16_t count);
    int (*write_sectors)(uint64_t lba, const uint8_t *buf, uint16_t count);
    int (*flush)(void);
} blk_device_t;

/* Register a block device. Returns index on success, -1 on failure. */
int blk_register(blk_device_t *dev);

/* Look up a block device by name. Returns index or -1. */
int blk_find(const char *name);

/* Get pointer to a registered device by index. */
blk_device_t *blk_get(int idx);

/* Number of registered block devices. */
int blk_count(void);

/* Read sectors from a device by name. */
int blk_read(const char *name, uint64_t lba, uint8_t *buf, uint16_t count);

/* Write sectors to a device by name. */
int blk_write(const char *name, uint64_t lba, const uint8_t *buf, uint16_t count);

/* Flush a device by name. */
int blk_flush(const char *name);

#endif /* INSANEOS_BLOCK_H */
