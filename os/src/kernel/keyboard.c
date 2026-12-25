#include "kernel.h"
#include "keyboard.h"
#include "hal.h"
#include "tty.h"
static int diagnostic_tty;

void keyboard_diagnostic_tty(void) { diagnostic_tty = 1; }

#define PS2_DATA   0x60
#define PS2_CMD    0x64
#define PS2_STATUS 0x64

#define KB_IRQ 1

static volatile char keybuf[KEYBUF_SIZE];
static volatile int  keybuf_head = 0;
static volatile int  keybuf_tail = 0;

static const char kc_map[128] = {
    0,  27,  '1','2','3','4','5','6','7','8','9','0','-','=','\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n',
    0,  'a','s','d','f','g','h','j','k','l',';','\'','`',
    0, '\\','z','x','c','v','b','n','m',',','.','/',0,
    '*',0,' ',0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,'7','8','9','-','4','5',
    '6','+','1','2','3','0','.'
};

static const char kc_map_shift[128] = {
    0,  27, '!','@','#','$','%','^','&','*','(',')','_','+','\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n',
    0,  'A','S','D','F','G','H','J','K','L',':','"','~',
    0, '|','Z','X','C','V','B','N','M','<','>','?',0,
    '*',0,' ',0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,'7','8','9','-','4','5',
    '6','+','1','2','3','0','.'
};

static volatile int shift_pressed = 0;
static volatile int ctrl_pressed  = 0;
static volatile int alt_pressed   = 0;
static uint8_t extended_key;
static uint8_t pause_bytes;

void keyboard_push_char(char c) {
    if (diagnostic_tty) {
        if (c != 0x1b) tty_input_push(c);
        return;
    }
    int next = (keybuf_head + 1) % KEYBUF_SIZE;
    if (next != keybuf_tail) {
        keybuf[keybuf_head] = c;
        keybuf_head = next;
    }
}

void keyboard_irq_handler(int_frame_t* frame, void* data) {
    (void)frame;
    (void)data;

    if (diagnostic_tty && (inb(PS2_STATUS) & 0x21) != 0x01) return;
    uint8_t scancode = inb(PS2_DATA);
    if (pause_bytes) { pause_bytes--; return; }
    if (scancode == 0xe1) {
        /* Pause's remaining five translated set-1 bytes include fake Ctrl. */
        pause_bytes = 5;
        extended_key = 0;
        return;
    }
    if (scancode == 0xe0) { extended_key = 1; return; }
    int extended = extended_key;
    extended_key = 0;
    int released = scancode & 0x80;
    uint8_t key = scancode & 0x7F;

    if (extended && key != 0x1d && key != 0x38 && key != 0x1c && key != 0x35) {
        /* Extended arrows share codes with numeric keypad digits. Do not
         * emit digits on a release or turn Print Screen's fake shift on. */
        if (!released && diagnostic_tty && (key == 0x48 || key == 0x50))
            tty_input_history_key(key == 0x48);
        return;
    }

    if (key == 0x2A || key == 0x36) {
        shift_pressed = !released;
        return;
    }
    if (key == 0x1D) {
        ctrl_pressed = !released;
        return;
    }
    if (key == 0x38) {
        alt_pressed = !released;
        return;
    }

    if (released) return;

    char c;
    if (shift_pressed)
        c = kc_map_shift[key];
    else
        c = kc_map[key];

    /* Route each PS/2 key just once. Serial and USB can share the TTY
     * without the shell also consuming a duplicate from the legacy ring. */
    if (diagnostic_tty && c) {
        if (c != 0x1b) tty_input_push(c);
        return;
    }
    if (c) {
        keyboard_push_char(c);
    }
}

void keyboard_init(void) {
    keybuf_head = keybuf_tail = 0;
    extended_key = pause_bytes = 0;

    uint8_t status = inb(PS2_STATUS);
    if (status == 0xff) {
        kprintf("[KEYBOARD] PS/2 controller absent; leaving USB/serial input available\n");
        return;
    }
    for (unsigned i = 0; i < 256 && (status & 1); i++) {
        inb(PS2_DATA);
        status = inb(PS2_STATUS);
        if (status == 0xff) return;
    }

    hal_irq_register(KB_IRQ, keyboard_irq_handler, NULL);

    kprintf("[KEYBOARD] PS/2 keyboard driver initialized on IRQ1\n");
}

int keyboard_data_available(void) {
    return (keybuf_head != keybuf_tail) ? 1 : 0;
}

int keyboard_getchar(void) {
    while (keybuf_head == keybuf_tail) {
        asm volatile("sti; hlt; cli");
    }
    char c = keybuf[keybuf_tail];
    keybuf_tail = (keybuf_tail + 1) % KEYBUF_SIZE;
    return c;
}
