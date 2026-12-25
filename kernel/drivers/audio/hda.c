/*
 * Intel HD Audio (HDA) controller driver.
 * Supports Intel High Definition Audio controllers found on most modern
 * Intel/AMD chipsets.
 *
 * Implements controller reset, capability read, and codec detection via
 * the HDA controller's state change status and codec address.
 */
#include "kernel.h"

/* HDA register offsets (from controller MMIO base) */
#define HDA_GCAP       0x00  /* Global capabilities */
#define HDA_VMIN       0x02  /* Minor version */
#define HDA_VMAJ       0x03  /* Major version */
#define HDA_OUTPAY     0x04  /* Output payload capability */
#define HDA_INPAY      0x06  /* Input payload capability */
#define HDA_GCAP2      0x08  /* Global capabilities 2 */
#define HDA_INTCTL     0x0C  /* Interrupt control */
#define HDA_INTSTS     0x0E  /* Interrupt status */
#define HDA_STS        0x10  /* Status */
#define HDA_CTL        0x10  /* Control */
#define HDA_WAKEEN     0x12  /* Wake enable */
#define HDA_STATESTS   0x14  /* State change status */
#define HDA_GCAP3      0x1A  /* Global capabilities 3 */

#define HDA_GCAP_64OK  (1u << 10)  /* 64-bit address support */
#define HDA_GCAP_NSHIFT 20         /* Number of streams shift */
#define HDA_GCAP_BIDSHIFT 16       /* Number of bidirectional streams shift */
#define HDA_GCAP_ICSHIFT 12        /* Input conversions shift */
#define HDA_GCAP_OCSHIFT 8         /* Output conversions shift */

#define HDA_CRST       (1u << 0)   /* Controller reset */
#define HDA_CINTEN     (1u << 0)   /* Interrupt enable */

static uint64_t hda_mmio_base = 0;
static int hda_ready = 0;
static uint16_t hda_vendor = 0, hda_device = 0;
static uint8_t hda_major = 0, hda_minor = 0;
static uint32_t hda_out_conversions = 0;
static uint32_t hda_in_conversions = 0;

static inline uint16_t hda_read16(uint32_t reg) {
    return inw((uint16_t)(hda_mmio_base & 0xFFFFFFFF) + reg);
}

static inline void hda_write16(uint32_t reg, uint16_t val) {
    outw((uint16_t)(hda_mmio_base & 0xFFFFFFFF) + reg, val);
}

static inline uint32_t hda_read32(uint32_t reg) {
    return inl((uint16_t)(hda_mmio_base & 0xFFFFFFFF) + reg);
}

static int hda_probe(uint64_t mmio_base) {
    hda_mmio_base = mmio_base;

    /* Check if controller responds */
    uint32_t gcap = hda_read32(HDA_GCAP);
    if (gcap == 0xFFFFFFFF)
        return -1;

    hda_major = hda_read16(HDA_VMAJ);
    hda_minor = hda_read16(HDA_VMIN);
    hda_out_conversions = (gcap >> HDA_GCAP_OCSHIFT) & 0xF;
    hda_in_conversions  = (gcap >> HDA_GCAP_ICSHIFT) & 0xF;

    kprintf("[Kernel] HDA: controller rev %u.%u detected\n",
            hda_major, hda_minor);
    kprintf("[Kernel] HDA: %u output, %u input conversions\n",
            hda_out_conversions, hda_in_conversions);

    return 0;
}

static int hda_detect_codecs(void) {
    /* Read state change status to detect codecs */
    uint32_t sts = hda_read32(HDA_STATESTS);
    int codec_count = 0;
    for (int i = 0; i < 32; i++) {
        if (sts & (1u << i)) {
            codec_count++;
            kprintf("[Kernel] HDA: codec detected at address %d\n", i);
        }
    }
    return codec_count;
}

void hda_init(uint64_t mmio_base, uint16_t vendor, uint16_t device) {
    hda_vendor = vendor;
    hda_device = device;

    if (hda_probe(mmio_base) != 0) {
        hda_ready = 0;
        kprintf("[Kernel] HDA: controller not responding\n");
        return;
    }

    /* Take controller out of reset */
    uint16_t ctl = hda_read16(HDA_CTL);
    hda_write16(HDA_CTL, (uint16_t)(ctl & ~HDA_CRST));
    for (volatile int i = 0; i < 1000; i++) {}
    hda_write16(HDA_CTL, (uint16_t)(ctl | HDA_CRST));

    /* Enable interrupts */
    hda_write16(HDA_INTCTL, HDA_CINTEN);

    /* Detect codecs */
    int codec_count = hda_detect_codecs();
    kprintf("[Kernel] HDA: %d codec(s) detected\n", codec_count);

    hda_ready = 1;
    kprintf("[Kernel] HDA: initialized (vendor 0x%04x device 0x%04x)\n",
            hda_vendor, hda_device);
}

int hda_available(void) { return hda_ready; }

uint16_t hda_get_vendor(void) { return hda_vendor; }
uint16_t hda_get_device(void) { return hda_device; }
uint32_t hda_get_output_conversions(void) { return hda_out_conversions; }
uint32_t hda_get_input_conversions(void)  { return hda_in_conversions; }
