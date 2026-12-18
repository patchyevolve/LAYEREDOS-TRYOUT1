#include "diagnostic_console.h"
#include "kernel.h"
#include "boot_info.h"
#include "vmm.h"
#include "diagnostic_font.inc"

#define FB_VA 0xFFFFFFB000000000ULL
#define FB_LIMIT (64ULL * 1024 * 1024)
#define MAX_COLS 160
#define MAX_ROWS 72
#define HEADER_ROWS 5

static volatile uint32_t* pixels;
static unsigned pitch, width, height, scale, cellw, cellh, cols, rows;
static unsigned row, col, step;
static uint32_t background, foreground, stripe, failure;
static int active, stopped;
static const char* stage = "Framebuffer initialization";
static char text[MAX_ROWS][MAX_COLS];
static char fault_line[80], regs_line[80];
static const char* panic_reason;

static void hex(char* dst, uint64_t val, unsigned n) {
    const char* digits = "0123456789ABCDEF";
    while (n) {
        --n;
        dst[n] = digits[val & 15];
        val >>= 4;
    }
}

static uint32_t rgb(const boot_fb_t* fb, uint32_t r, uint32_t g, uint32_t b) {
    return (r << fb->red) | (g << fb->green) | (b << fb->blue);
}

static void glyph(unsigned r, unsigned c, char ch, uint32_t bg) {
    const unsigned code = (unsigned char)ch;
    const uint8_t* bits = glyphs[(code >= 32 && code <= 126 ? code : '?') - 32];
    for (unsigned y = 0; y < cellh; y++) {
        volatile uint32_t* dst = pixels + (r * cellh + y) * pitch + c * cellw;
        unsigned mask = bits[y / scale];
        for (unsigned x = 0; x < cellw; x++)
            dst[x] = (mask & (0x80U >> (x / scale))) ? foreground : bg;
    }
}

static void label(unsigned line, const char* s, uint32_t bg) {
    for (unsigned c = 0; c < cols; c++)
        glyph(line, c, *s ? *s++ : ' ', bg);
}

static void header(void) {
    char checkpoint[144] = "Last checkpoint 00: ";
    checkpoint[16] = '0' + (step / 10) % 10;
    checkpoint[17] = '0' + step % 10;
    kstrncat(checkpoint, stage, sizeof(checkpoint) - 21);
    enum boot_mode mode = boot_info_mode();
    const char* title = opertur_diag_build ? "OPERtur | UEFI LIVE DIAGNOSTICS | RAM ONLY" :
        mode == BOOT_UEFI_DISK ? "OPERtur | UEFI INSTALLED SYSTEM" :
        mode == BOOT_LIVE ? "OPERtur | UEFI LIVE | RAM ONLY" : "OPERtur | UEFI INSTALLER";
    label(0, stopped ? "KERNEL PANIC | HALTED - Photograph this screen" : title,
          stopped ? failure : stripe);
    label(1, checkpoint, stripe);
    label(2, stopped && panic_reason ? panic_reason :
             opertur_diag_build ? "Internal disks disabled | COM1 mirrors the boot log" :
                                  "Screen and keyboard | COM1 mirrors the boot log", stripe);
    label(3, fault_line, stripe);
    label(4, regs_line, stripe);
}

err_t diag_console_init(const boot_fb_t* fb) {
    if (!fb || fb->bpp != 32 || fb->width < 640 || fb->height < 400 ||
        fb->width > 4096 || fb->height > 2160 || fb->pitch < fb->width * 4U ||
        (fb->pitch & 3) || (fb->addr & 3)) return ERR_INVAL;
    uint64_t size = (uint64_t)fb->pitch * fb->height;
    /* Avoid mapping the kernel's low-memory RAM aperture as device memory. */
    if (fb->addr < BOOT_IDENTITY_LIMIT || size > FB_LIMIT ||
        fb->addr >= ((1ULL << 52) - size)) return ERR_INVAL;
    uint64_t pml4 = vmm_get_kernel_pml4();
    uint64_t base = fb->addr & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t offset = fb->addr - base;
    uint64_t mapped = 0;
    for (; mapped < size + offset; mapped += PAGE_SIZE) {
        /* PWT/PCD: uncacheable framebuffer MMIO, writable and non-executable. */
        err_t e = vmm_map_page(pml4, FB_VA + mapped, base + mapped,
                               PAGE_WRITE | PAGE_NX | (1ULL << 3) | (1ULL << 4));
        if (e != ERR_OK) {
            while (mapped) { mapped -= PAGE_SIZE; vmm_unmap_page(pml4, FB_VA + mapped); }
            return e;
        }
    }
    pixels = (volatile uint32_t*)(FB_VA + offset);
    width = fb->width; height = fb->height; pitch = fb->pitch / 4;
    scale = width >= 1000 ? 2 : 1;
    cellw = 8 * scale; cellh = 16 * scale;
    cols = width / cellw; if (cols > MAX_COLS) cols = MAX_COLS;
    rows = height / cellh - HEADER_ROWS; if (rows > MAX_ROWS) rows = MAX_ROWS;
    background = rgb(fb, 11, 18, 30);
    foreground = rgb(fb, 235, 245, 255);
    stripe = rgb(fb, 23, 54, 80);
    failure = rgb(fb, 137, 30, 39);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) pixels[y * pitch + x] = background;
    kmemset(text, ' ', sizeof(text));
    active = 1;
    header();
    return ERR_OK;
}

int diag_console_active(void) { return active; }

void diag_console_stage(unsigned n, const char* description) {
    step = n;
    stage = description;
    if (active) header();
}

void diag_console_fault(unsigned vector, uint64_t rip, uint64_t error, uint64_t address) {
    kstrncpy(fault_line, "Vector 00h | RIP 0000000000000000 | ERR 00000000", sizeof(fault_line));
    hex(fault_line + 7, vector, 2);
    hex(fault_line + 17, rip, 16);
    hex(fault_line + 40, error, 8);
    if (vector == 14) {
        kstrncpy(regs_line, "Fault address (CR2): 0000000000000000", sizeof(regs_line));
        hex(regs_line + 21, address, 16);
    }
}

void diag_console_panic(const char* reason) {
    panic_reason = reason;
    stopped = 1;
    if (active) header();
}

static void advance(void) {
    col = 0;
    if (++row < rows) return;
    row = rows - 1;
    for (unsigned r = 0; r < rows; r++) {
        for (unsigned c = 0; c < cols; c++) {
            char next = r + 1 < rows ? text[r + 1][c] : ' ';
            if (text[r][c] != next) {
                text[r][c] = next;
                glyph(r + HEADER_ROWS, c, next, background);
            }
        }
    }
}

void diag_console_put(char c) {
    if (!active) return;
    if (c == '\r') { col = 0; return; }
    if (c == '\n') { advance(); return; }
    if (c == '\b' || (unsigned char)c == 127) {
        if (col) {
            --col;
            text[row][col] = ' ';
            glyph(row + HEADER_ROWS, col, ' ', background);
        }
        return;
    }
    if (c == '\t') {
        unsigned n = 4 - col % 4;
        while (n--) diag_console_put(' ');
        return;
    }
    if ((unsigned char)c < 32) return;
    if (col >= cols) advance();
    if ((unsigned char)c > 126) c = '?';
    text[row][col] = c;
    glyph(row + HEADER_ROWS, col++, c, background);
}
