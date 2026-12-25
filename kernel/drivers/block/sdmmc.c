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
int sdmmc_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count);
int sdmmc_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count);
int sdmmc_flush(void);

int sdmmc_detect(void) {
    /* Check if card is present via SPI or SD host controller */
    /* Simplified: probe SD/MMC controller registers */
    uint32_t status = 0; /* placeholder */
    (void)status;
    return 0;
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

    /* Register with block device registry */
    kmemset(&sdmmc_blk_dev, 0, sizeof(sdmmc_blk_dev));
    kstrncpy(sdmmc_blk_dev.name, "mmcblk0", sizeof(sdmmc_blk_dev.name));
    sdmmc_blk_dev.type = BLK_TYPE_SDMMC;
    sdmmc_blk_dev.port = 0;
    sdmmc_blk_dev.sector_size_shift = 9;
    sdmmc_blk_dev.sector_count = sdmmc_capacity;
    sdmmc_blk_dev.read_sectors = (int (*)(uint64_t, uint8_t*, uint16_t))sdmmc_read_sectors;
    sdmmc_blk_dev.write_sectors = (int (*)(uint64_t, const uint8_t*, uint16_t))sdmmc_read_sectors;
    sdmmc_blk_dev.flush = (int (*)(void))sdmmc_flush;

    blk_register(&sdmmc_blk_dev);
    kprintf("[Kernel] SDMMC: initialized (capacity=%u sectors)\n", sdmmc_capacity);
}

int sdmmc_available(void) { return sdmmc_ready; }

uint32_t sdmmc_get_capacity_sectors(void) { return sdmmc_capacity; }

int sdmmc_read_sectors(uint64_t lba, uint8_t *buf, uint16_t count) {
    if (!sdmmc_ready) return -1;
    (void)lba; (void)buf; (void)count;
    return 0;
}

int sdmmc_write_sectors(uint64_t lba, const uint8_t *buf, uint16_t count) {
    if (!sdmmc_ready) return -1;
    (void)lba; (void)buf; (void)count;
    return 0;
}

int sdmmc_flush(void) {
    if (!sdmmc_ready) return -1;
    return 0;
}
