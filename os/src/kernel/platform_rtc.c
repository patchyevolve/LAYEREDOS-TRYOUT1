#include "platform_rtc.h"
#include "kernel.h"
#include "hal.h"
#include "sync.h"

static spinlock_t rtc_lock = { .name = "platform-rtc" };
static const uint8_t fields[] = {0, 2, 4, 7, 8, 9, 0x32, 0x0b};
static uint8_t read_register(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}
static int snapshot(uint8_t out[sizeof fields]) {
    if ((read_register(0x0a) & 0x80) || !(read_register(0x0d) & 0x80)) return 0;
    for (unsigned i = 0; i < sizeof fields; ++i) out[i] = read_register(fields[i]);
    return !(read_register(0x0a) & 0x80);
}
static int value(uint8_t b, int binary) {
    if (binary) return b;
    if ((b & 15) > 9 || (b >> 4) > 9) return -1;
    return (b >> 4) * 10 + (b & 15);
}
static int leap(int y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }

int platform_rtc_epoch(uint64_t *out) {
    /* This port has only qualified the standard QEMU TCG RTC. */
    if (!out || !hal_is_qemu_tcg()) return ERR_NOSYS;
    uint8_t a[sizeof fields], b[sizeof fields];
    int valid = 0;
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        cpu_flags_t flags;
        spinlock_acquire(&rtc_lock, &flags);
        valid = snapshot(a) && snapshot(b) && !kmemcmp(a, b, sizeof a);
        spinlock_release(&rtc_lock, flags);
        if (valid) break;
        hal_udelay(50);
    }
    if (!valid || (a[7] & 0x80)) return ERR_IO;
    int binary = !!(a[7] & 4), hour24 = !!(a[7] & 2);
    int sec = value(a[0], binary), min = value(a[1], binary);
    int hour = value(a[2] & 0x7f, binary), day = value(a[3], binary);
    int month = value(a[4], binary), yy = value(a[5], binary);
    /* MC146818-compatible QEMU stores the century as BCD. */
    int century = value(a[6], 0);
    if (sec < 0 || sec > 59 || min < 0 || min > 59 || yy < 0 || yy > 99 ||
        century != 20 || month < 1 || month > 12 || hour < 0 || day < 1)
        return ERR_IO;
    if (!hour24) {
        if (hour < 1 || hour > 12) return ERR_IO;
        hour = hour % 12 + ((a[2] & 0x80) ? 12 : 0);
    } else if (hour > 23 || (a[2] & 0x80)) return ERR_IO;
    const uint8_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int y = century * 100 + yy;
    if (day > mdays[month - 1] + (month == 2 && leap(y))) return ERR_IO;
    uint64_t days = (uint64_t)day - 1;
    for (int yr = 1970; yr < y; ++yr) days += 365U + leap(yr);
    for (int m = 1; m < month; ++m) days += mdays[m-1] + (m == 2 && leap(y));
    *out = ((days * 24U + (unsigned)hour) * 60U + (unsigned)min) * 60U + (unsigned)sec;
    return ERR_OK;
}
