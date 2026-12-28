/*
 * SD/MMC card driver.
 * Supports SD and MMC memory cards via SPI or native interface.
 * Registered with the block device registry (lsblk).
 */
#include "kernel.h"
#include "block.h"

static uint32_t sdmmc_capacity = 0;
static int sdmmc_ready = 0;
static uint32_t sdmmc_rca = 0;
static int sdmmc_card_type = 0; /* 0=none, 1=SD, 2=MMC */

static blk_device_t sdmmc_blk_dev;

/* Forward declarations */
int sdmmc_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count);
int sdmmc_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count);
int sdmmc_flush(blk_device_t *dev);

int sdmmc_detect(void) {
    /* No SD/MMC host controller is implemented yet; report no card so that
     * we do not register a bogus zero-sector block device. */
    (void)0;
    return -1;
}

void sdmmc_init(void) {
    sdmmc_ready = 1;
    sdmmc_capacity = 0;
    sdmmc_rca = 0;
    sdmmc_card_type = 0;

    /* Attempt card detection */
    if (sdmmc_detect() != 0) {
        sdmmc_ready = 0;
        kprintf("[Kernel] SDMMC: no card detected\n");
        return;
    }

    sdmmc_ready = 1;

    /* Register with block device registry */
    kmemset(&sdmmc_blk_dev, 0, sizeof(sdmmc_blk_dev));
    kstrncpy(sdmmc_blk_dev.name, "mmcblk0", sizeof(sdmmc_blk_dev.name));
    sdmmc_blk_dev.type = BLK_TYPE_SDMMC;
    sdmmc_blk_dev.port = 0;
    sdmmc_blk_dev.sector_size_shift = 9;
    sdmmc_blk_dev.sector_count = sdmmc_capacity;

    static const blk_ops_t sdmmc_ops = {
        .read_sectors  = sdmmc_read_sectors,
        .write_sectors = sdmmc_write_sectors,
        .flush         = sdmmc_flush,
        .get_capacity  = NULL,
        .get_sector_size = NULL,
    };
    sdmmc_blk_dev.ops = &sdmmc_ops;

    blk_register(&sdmmc_blk_dev);
    kprintf("[Kernel] SDMMC: initialized (capacity=%u sectors)\n", sdmmc_capacity);
}

int sdmmc_available(void) { return sdmmc_ready; }

uint32_t sdmmc_get_capacity_sectors(void) { return sdmmc_capacity; }

int sdmmc_read_sectors(blk_device_t *dev, uint64_t lba, uint8_t *buf, uint16_t count) {
    (void)dev;
    if (!sdmmc_ready) return -1;
    (void)lba; (void)buf; (void)count;
    return 0;
}

int sdmmc_write_sectors(blk_device_t *dev, uint64_t lba, const uint8_t *buf, uint16_t count) {
    (void)dev;
    if (!sdmmc_ready) return -1;
    (void)lba; (void)buf; (void)count;
    return 0;
}

int sdmmc_flush(blk_device_t *dev) {
    (void)dev;
    if (!sdmmc_ready) return -1;
    return 0;
}
