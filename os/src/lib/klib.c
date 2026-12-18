#include "kernel.h"
#include "hal.h"
#include "diagnostic_console.h"

#define UART_LSR 0x3FD
#define UART_THR 0x3F8
#define VGA_ADDR   0xB8000
#define VGA_COLS   80
#define VGA_ROWS   25

static char hexdigits[] = "0123456789ABCDEF";
#define INT64_MIN (-9223372036854775807LL - 1LL)

static volatile uint16_t* const vga_buf = (volatile uint16_t*)(KERNEL_VMA_BASE + VGA_ADDR);
static int vga_row = 0;
static int vga_col = 0;
static int serial_only_console = 0;
void kconsole_set_serial_only(void) { serial_only_console = 1; }
/* Lowest-level lock: the renderer never schedules, allocates, or calls
 * the formatter. Do not use a lockdep-tracked lock in a logging sink. */
static unsigned console_lock;
static unsigned emergency_console;
#define CONSOLE_RECORD_MAX 512

void kconsole_emergency(void) {
    __atomic_store_n(&emergency_console, 1, __ATOMIC_RELEASE);
}

static void vga_scroll(void) {
    for (int i = 0; i < (VGA_ROWS - 1) * VGA_COLS; i++)
        vga_buf[i] = vga_buf[i + VGA_COLS];
    for (int i = (VGA_ROWS - 1) * VGA_COLS; i < VGA_ROWS * VGA_COLS; i++)
        vga_buf[i] = (uint16_t)' ' | (0x07 << 8);
    vga_row = VGA_ROWS - 1;
}

static void vga_update_cursor(void) {
    uint16_t pos = vga_row * VGA_COLS + vga_col;
    outb(0x3D4, 14);
    outb(0x3D5, (uint8_t)(pos >> 8));
    outb(0x3D4, 15);
    outb(0x3D5, (uint8_t)(pos & 0xFF));
}

/* Optional kmsg buffer; linked when kmsg.c is compiled in */
extern void kmsg_putchar(char c) __attribute__((weak));

static void uart_tx(char c) {
    /* Some laptops have no usable legacy UART; never hang the display. */
    for (unsigned i = 0; i < 8192; i++) {
        uint8_t status = inb(UART_LSR);
        if (status == 0xff) return;
        if (status & 0x20) { outb(UART_THR, (uint8_t)c); return; }
    }
}

static void console_serial(char c) {
    if (c == '\n') uart_tx('\r');
    uart_tx(c);
}

static void console_render(const char* buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char c = buf[i];
        if (kmsg_putchar) kmsg_putchar(c);
        console_serial(c);
        if (serial_only_console) {
            if (diag_console_active()) diag_console_put(c);
            continue;
        }
        if (c == '\n') { vga_col = 0; vga_row++; }
        else if (c == '\r') { vga_col = 0; }
        else if (c == '\b' || c == 127) { if (vga_col > 0) vga_col--; }
        else if (c >= ' ') {
            vga_buf[vga_row * VGA_COLS + vga_col] = (uint16_t)c | (0x07 << 8);
            vga_col++;
        }
        if (vga_col >= VGA_COLS) { vga_col = 0; vga_row++; }
        if (vga_row >= VGA_ROWS) vga_scroll();
    }
    if (!serial_only_console) vga_update_cursor();
}

/* Each normal publication is owned by one CPU. Formatting and userspace
 * copies happen outside the lock; IRQs stay off only for the bounded write.
 * A fatal trap can interrupt the owner itself, and a panicking CPU may
 * stop holding a lock forever. Emergency output deliberately bypasses
 * the graphics sink and kmsg ring (including when dumping that ring). */
static void console_record(const char* buf, size_t len) {
    if (len == 0) return;
    cpu_flags_t irq = hal_save_irq();
    while (!__atomic_load_n(&emergency_console, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&console_lock, 1, __ATOMIC_ACQUIRE)) {
            int emergency = __atomic_load_n(&emergency_console, __ATOMIC_ACQUIRE);
            if (!emergency) console_render(buf, len);
            __atomic_store_n(&console_lock, 0, __ATOMIC_RELEASE);
            if (!emergency) {
                hal_restore_irq(irq);
                return;
            }
            break;
        }
        while (__atomic_load_n(&console_lock, __ATOMIC_RELAXED) &&
               !__atomic_load_n(&emergency_console, __ATOMIC_ACQUIRE))
            asm volatile("pause");
    }
    for (size_t i = 0; i < len; i++) console_serial(buf[i]);
    hal_restore_irq(irq);
}

void kconsole_write(const char* buf, size_t len) {
    while (len) {
        size_t n = len < CONSOLE_RECORD_MAX ? len : CONSOLE_RECORD_MAX;
        console_record(buf, n);
        buf += n;
        len -= n;
    }
}

void kputchar(char c) {
    console_record(&c, 1);
}

void kputs(const char* s) {
    kconsole_write(s, kstrlen(s));
}

/* Flush one complete formatted line, or a bounded chunk for long lines.
 * An unfinished line (for example the interactive prompt) is published on
 * return instead of waiting for a later newline. */
typedef struct {
    char buf[CONSOLE_RECORD_MAX];
    size_t len;
} console_format_t;

static void format_flush(console_format_t* f) {
    console_record(f->buf, f->len);
    f->len = 0;
}

static void format_char(console_format_t* f, char c) {
    f->buf[f->len++] = c;
    if (c == '\n' || f->len == sizeof(f->buf)) format_flush(f);
}

static void format_string(console_format_t* f, const char* s) {
    while (*s) format_char(f, *s++);
}

static void kprint_int64(console_format_t* f, int64_t v, int base, int pad) {
    char buf[24];
    int neg = 0;
    int pos = 0;
    if (base == 10 && v < 0) {
        if (v == INT64_MIN) {
            format_string(f, "-9223372036854775808");
            return;
        }
        neg = 1; v = -v;
    }
    uint64_t uv = (uint64_t)v;
    if (uv == 0) { buf[pos++] = '0'; }
    while (uv > 0) {
        buf[pos++] = hexdigits[uv % base];
        uv /= base;
    }
    while (pos < pad && pos < (int)sizeof(buf) - 1) buf[pos++] = '0';
    if (neg) buf[pos++] = '-';
    for (int i = pos - 1; i >= 0; i--) format_char(f, buf[i]);
}

static void kprint_uint64(console_format_t* f, uint64_t v, int pad) {
    char buf[24];
    int pos = 0;
    if (v == 0) { buf[pos++] = '0'; }
    while (v > 0) {
        buf[pos++] = '0' + (v % 10);
        v /= 10;
    }
    while (pos < pad && pos < (int)sizeof(buf) - 1) buf[pos++] = '0';
    for (int i = pos - 1; i >= 0; i--) format_char(f, buf[i]);
}

static void format_hex(console_format_t* f, uint64_t v) {
    format_string(f, "0x");
    for (int i = 60; i >= 0; i -= 4) {
        format_char(f, hexdigits[(v >> i) & 0xF]);
    }
}

static void kputhex_trim(console_format_t* f, uint64_t v) {
    format_string(f, "0x");
    int shift = 60;
    while (shift > 0 && !((v >> shift) & 0xF)) shift -= 4;
    for (int i = shift; i >= 0; i -= 4)
        format_char(f, hexdigits[(v >> i) & 0xF]);
}

void kputhex(uint64_t v) {
    console_format_t f;
    f.len = 0;
    format_hex(&f, v);
    format_flush(&f);
}

void kputdec(uint64_t v, int pad) {
    console_format_t f;
    f.len = 0;
    kprint_uint64(&f, v, pad);
    format_flush(&f);
}

int kvsnprintf(char* buf, size_t size, const char* fmt, __builtin_va_list ap) {
    if (!buf || size == 0) return 0;
    int written = 0;
    for (const char* p = fmt; *p; p++) {
        if (written >= (int)size - 1) break;
        if (*p != '%') { buf[written++] = *p; continue; }
        p++;
        int left = 0;
        if (*p == '-') { left = 1; p++; }
        int pad = 0;
        while (*p >= '0' && *p <= '9') { pad = pad * 10 + (*p - '0'); p++; }
        int lc = 0;
        while (*p == 'l') { lc++; p++; }
        char tmp[64];
        int ti = 0;
        int len;
        if (*p == '%') { buf[written++] = '%'; continue; }
        switch (*p) {
            case 'd': {
                int64_t v;
                if (lc >= 2) v = __builtin_va_arg(ap, long long);
                else if (lc == 1) v = __builtin_va_arg(ap, long);
                else v = __builtin_va_arg(ap, int);
                uint64_t uv;
                int neg = 0;
                if (v < 0) {
                    if ((uint64_t)v == 0x8000000000000000ULL) { uv = 0x8000000000000000ULL; neg = 1; }
                    else { neg = 1; uv = (uint64_t)(-v); }
                } else { uv = (uint64_t)v; }
                do { tmp[ti++] = '0' + (uv % 10); uv /= 10; } while (uv > 0);
                if (neg) tmp[ti++] = '-';
                len = ti;
                for (int i = len - 1; i >= 0 && written < (int)size - 1; i--)
                    buf[written++] = tmp[i];
                while (left && written < pad + len - (neg ? 1 : 0) && written < (int)size - 1)
                    buf[written++] = ' ';
                break;
            }
            case 'u': {
                uint64_t v;
                if (lc >= 2) v = __builtin_va_arg(ap, unsigned long long);
                else if (lc == 1) v = __builtin_va_arg(ap, unsigned long);
                else v = __builtin_va_arg(ap, unsigned int);
                do { tmp[ti++] = '0' + (v % 10); v /= 10; } while (v > 0);
                len = ti;
                for (int i = len - 1; i >= 0 && written < (int)size - 1; i--)
                    buf[written++] = tmp[i];
                while (left && written < pad + len && written < (int)size - 1)
                    buf[written++] = ' ';
                break;
            }
            case 'x': {
                uint64_t v;
                if (lc >= 2) v = __builtin_va_arg(ap, unsigned long long);
                else if (lc == 1) v = __builtin_va_arg(ap, unsigned long);
                else v = __builtin_va_arg(ap, unsigned int);
                if (written < (int)size - 1) buf[written++] = '0';
                if (written < (int)size - 1) buf[written++] = 'x';
                int significant = 0;
                for (int i = 60; i >= 0 && written < (int)size - 1; i -= 4) {
                    int nib = (v >> i) & 0xF;
                    if (nib || significant || i == 0) {
                        buf[written++] = hexdigits[nib];
                        significant = 1;
                    }
                }
                break;
            }
            case 's': {
                const char* s = __builtin_va_arg(ap, const char*);
                if (!s) s = "(null)";
                len = 0;
                while (s[len]) len++;
                if (!left)
                    while (len < pad && written < (int)size - 1) { buf[written++] = ' '; pad--; }
                while (*s && written < (int)size - 1) buf[written++] = *s++;
                while (left && pad > 0 && written < (int)size - 1) { buf[written++] = ' '; pad--; }
                break;
            }
            case 'c': {
                int c = __builtin_va_arg(ap, int);
                buf[written++] = (char)c;
                break;
            }
            default:
                buf[written++] = '%';
                if (*p && written < (int)size - 1) buf[written++] = *p;
                break;
        }
    }
    buf[written] = '\0';
    return written;
}

void kprintf(const char* fmt, ...) {
    console_format_t f;
    f.len = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    for (const char* p = fmt; *p; p++) {
        if (*p != '%') { format_char(&f, *p); continue; }
        p++;
        int pad = 0;
        if (*p >= '0' && *p <= '9') {
            while (*p >= '0' && *p <= '9') { pad = pad * 10 + (*p - '0'); p++; }
        }
        int lc = 0;
        while (*p == 'l') { lc++; p++; }
        if (!*p) { format_char(&f, '%'); break; }
        if (*p == '%') { format_char(&f, '%'); continue; }
        switch (*p) {
            case 'd': {
                int64_t v;
                if (lc >= 2) v = __builtin_va_arg(ap, long long);
                else if (lc == 1) v = __builtin_va_arg(ap, long);
                else v = __builtin_va_arg(ap, int);
                kprint_int64(&f, v, 10, pad);
                break;
            }
            case 'u': {
                uint64_t v;
                if (lc >= 2) v = __builtin_va_arg(ap, unsigned long long);
                else if (lc == 1) v = __builtin_va_arg(ap, unsigned long);
                else v = __builtin_va_arg(ap, unsigned int);
                kprint_uint64(&f, v, pad);
                break;
            }
            case 'x': {
                uint64_t v;
                if (lc >= 2) v = __builtin_va_arg(ap, unsigned long long);
                else if (lc == 1) v = __builtin_va_arg(ap, unsigned long);
                else v = __builtin_va_arg(ap, unsigned int);
                kputhex_trim(&f, v);
                break;
            }
            case 'p': {
                void* pv = __builtin_va_arg(ap, void*);
                format_hex(&f, (uint64_t)pv);
                break;
            }
            case 's': {
                const char* s = __builtin_va_arg(ap, const char*);
                format_string(&f, s ? s : "(null)");
                break;
            }
            case 'c': {
                int c = __builtin_va_arg(ap, int);
                format_char(&f, c);
                break;
            }
            default:
                format_char(&f, '%');
                format_char(&f, *p);
                break;
        }
    }
    __builtin_va_end(ap);
    format_flush(&f);
}

static void kdump_stack(void) {
    kprintf("\n====== STACK TRACE ======\n");
    uint64_t* rbp;
    __asm__ volatile ("mov %%rbp, %0" : "=r"(rbp));
    int depth = 0;
    while (rbp && depth < 32) {
        /* Validate frame pointer before dereferencing:
         * must be in kernel virtual address space and 8-byte aligned */
        if ((uint64_t)rbp < 0xFFFFFFFFC0000000ULL ||
            ((uint64_t)rbp) & 7) {
            kprintf("  [%d] <corrupted frame pointer %p>\n", depth, (void*)rbp);
            break;
        }
        uint64_t rip = rbp[1];
        /* Filter obvious garbage: return address should be in kernel space */
        if (rip >= 0xFFFFFFFFC0000000ULL && rip < 0xFFFFFFFFE0000000ULL)
            kprintf("  [%d] %p\n", depth, (void*)rip);
        else
            kprintf("  [%d] %p (spurious)\n", depth, (void*)rip);
        rbp = (uint64_t*)rbp[0];
        depth++;
    }
    kprintf("=========================\n");
}

/* Optional panic recovery hooks */
extern void kmsg_dump(void) __attribute__((weak));
extern void emergency_sync(void) __attribute__((weak));
extern void panic_reboot(void) __attribute__((weak));

void kpanic(const char* msg, ...) {
    kconsole_emergency();
    /* Re-entrancy guard: if we fault while panicking, just halt */
    static volatile int panicking = 0;
    if (__sync_lock_test_and_set(&panicking, 1)) {
        (void)msg;
        for (;;) { asm volatile("cli; hlt"); }
    }

    __builtin_va_list ap;
    __builtin_va_start(ap, msg);
    if (opertur_diag_build) diag_console_panic(msg);
    kprintf("\n====== KERNEL PANIC ======\n");
    kprintf("  Message: ");
    for (const char* p = msg; *p; p++) {
        if (*p != '%') { kputchar(*p); continue; }
        p++;
        switch (*p) {
            case 's': kputs(__builtin_va_arg(ap, const char*)); break;
            case 'x': kputhex(__builtin_va_arg(ap, uint64_t)); break;
            case 'd': kprintf("%lld", (long long)__builtin_va_arg(ap, int64_t)); break;
            default: kputchar(*p); break;
        }
    }
    __builtin_va_end(ap);
    kdump_stack();
    kprintf("\n==========================\n");

    if (opertur_diag_build) {
        kputs("[PANIC] Live diagnostics halted. Photograph the reason and checkpoint.\n");
        for (;;) asm volatile("cli; hlt");
    }

    /* Panic recovery: dump recent log, sync filesystems, reboot */
    if (kmsg_dump) kmsg_dump();
    if (emergency_sync) emergency_sync();
    if (panic_reboot) panic_reboot();

    for (;;) { asm volatile("cli; hlt"); }
}

int kstrcmp(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int kstrncmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (a[i] == '\0') return 0;
    }
    return 0;
}

char* kstrncat(char* d, const char* s, size_t n) {
    char* ret = d;
    while (*d) d++;
    while (n-- > 0 && *s) { *d++ = *s++; }
    *d = '\0';
    return ret;
}

const char* kstrstr(const char* haystack, const char* needle) {
    if (!*needle) return haystack;
    for (; *haystack; haystack++) {
        const char* h = haystack;
        const char* n = needle;
        while (*n && *h == *n) { h++; n++; }
        if (!*n) return haystack;
    }
    return NULL;
}

int kmemcmp(const void* a, const void* b, size_t n) {
    const unsigned char* pa = (const unsigned char*)a;
    const unsigned char* pb = (const unsigned char*)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

size_t kstrlen(const char* s) {
    size_t n = 0;
    while (*s++) n++;
    return n;
}

char* kstrncpy(char* d, const char* s, size_t n) {
    char* r = d;
    while (n > 0 && *s) { *d++ = *s++; n--; }
    while (n > 0) { *d++ = 0; n--; }
    return r;
}

void* kmemset(void* d, int c, size_t n) {
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

void* kmemcpy(void* d, const void* s, size_t n) {
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    while (n--) *dp++ = *sp++;
    return d;
}


