#include "kernel.h"

/*
 * CMOS real-time clock (MC146818 compatible). Reads wall-clock time as local
 * time; handles BCD and 12-hour modes and waits out clock updates.
 */

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static uint8_t cmos_read(uint8_t reg) {
    outb(CMOS_ADDR, reg); /* NMI stays enabled (bit 7 = 0) */
    return inb(CMOS_DATA);
}

static int update_in_progress(void) {
    return (cmos_read(0x0A) & 0x80) != 0;
}

static uint8_t bcd_to_bin(uint8_t v) {
    return (uint8_t)((v & 0x0F) + ((v >> 4) * 10));
}

int rtc_read(int *year, int *month, int *day, int *hour, int *minute, int *second) {
    /* Read twice until stable: the RTC may tick between the two reads. */
    for (int tries = 0; tries < 4; tries++) {
        while (update_in_progress());

        uint8_t sec = cmos_read(0x00);
        uint8_t mi  = cmos_read(0x02);
        uint8_t hr  = cmos_read(0x04);
        uint8_t dy  = cmos_read(0x07);
        uint8_t mo  = cmos_read(0x08);
        uint8_t yr  = cmos_read(0x09);
        uint8_t regB = cmos_read(0x0B);

        while (update_in_progress());

        uint8_t sec2 = cmos_read(0x00);
        if (sec != sec2) continue; /* clock updated while reading */

        int pm = hr & 0x80;
        hr &= 0x7F;
        if (!(regB & 0x04)) { /* not binary: values are BCD */
            sec = bcd_to_bin(sec);
            mi  = bcd_to_bin(mi);
            hr  = bcd_to_bin(hr);
            dy  = bcd_to_bin(dy);
            mo  = bcd_to_bin(mo);
            yr  = bcd_to_bin(yr);
        }
        if (!(regB & 0x02)) { /* 12-hour mode */
            if (hr == 12) hr = 0;
            if (pm) hr = (uint8_t)(hr + 12);
        }

        *second = sec;
        *minute = mi;
        *hour = hr;
        *day = dy;
        *month = mo;
        *year = 2000 + yr;
        return 0;
    }
    return -1;
}
