#include "keyboard.h"
#include "io.h"
#include "isr.h"
#include "irq.h"
#include "pic.h"
#include "mouse.h"
#include "proc.h"

static volatile bool_t seen;
bool_t keyboard_seen(void) { return seen; }

/* Keyboard state tracking */
static bool_t lshift   = false;
static bool_t rshift   = false;
static bool_t lctrl    = false;
static bool_t rctrl    = false;
static bool_t lalt     = false;
static bool_t ralt     = false;
static bool_t capslock = false;
static bool_t extended = false;

/* Circular input buffer */
static volatile char    kbd_buffer[KEYBOARD_BUFFER_SIZE];
static volatile uint16_t kbd_head = 0;
static volatile uint16_t kbd_tail = 0;

/* Scancode set 1 → ASCII (unshifted) */
static const char kbd_lower[128] = {
    0,    0x1B, '1',  '2',  '3',  '4',  '5',  '6',
    '7',  '8',  '9',  '0',  '-',  '=',  '\b', '\t',
    'q',  'w',  'e',  'r',  't',  'y',  'u',  'i',
    'o',  'p',  '[',  ']',  '\n', 0,    'a',  's',
    'd',  'f',  'g',  'h',  'j',  'k',  'l',  ';',
    '\'', '`',  0,    '\\', 'z',  'x',  'c',  'v',
    'b',  'n',  'm',  ',',  '.',  '/',  0,    '*',
    0,    ' ',  0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0
};

/* Scancode set 1 → ASCII (shifted) */
static const char kbd_upper[128] = {
    0,    0x1B, '!',  '@',  '#',  '$',  '%',  '^',
    '&',  '*',  '(',  ')',  '_',  '+',  '\b', '\t',
    'Q',  'W',  'E',  'R',  'T',  'Y',  'U',  'I',
    'O',  'P',  '{',  '}',  '\n', 0,    'A',  'S',
    'D',  'F',  'G',  'H',  'J',  'K',  'L',  ':',
    '"',  '~',  0,    '|',  'Z',  'X',  'C',  'V',
    'B',  'N',  'M',  '<',  '>',  '?',  0,    '*',
    0,    ' ',  0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0,
    0,    0,    0,    0,    0,    0,    0,    0
};

/* Interrupt-safety helpers: save/restore EFLAGS instead of blind cli/sti,
 * so code called from an IRQ (IF already 0) or from a caller's critical
 * section never re-enables interrupts behind its back. */
static uint32_t kbd_lock(void) {
    uint32_t flags;
    __asm__ volatile ("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void kbd_unlock(uint32_t flags) {
    __asm__ volatile ("pushl %0; popfl" :: "r"(flags) : "memory");
}

static void kbd_buf_put(char c) {
    uint16_t next = (kbd_head + 1) % KEYBOARD_BUFFER_SIZE;
    if (next != kbd_tail) {
        kbd_buffer[kbd_head] = c;
        __asm__ volatile ("" ::: "memory");
        kbd_head = next;
        proc_notify_console();      /* wake pollers blocked on stdin */
    }
}

/* Inject a character from another input device (USB HID keyboard). */
void keyboard_push_char(char c) {
    if (c != 0 && (uint8_t)c <= KEY_F12) {
        uint32_t flags = kbd_lock();
        kbd_buf_put(c);
        kbd_unlock(flags);
    }
}

/* Process a single scancode byte. Called from both IRQ and polling path. */
static void kbd_process_scancode(uint8_t scancode) {
    /* Critical section so the ring-buffer indices cannot be torn
     * by a concurrent read on the other path. Restores IF on exit. */
    uint32_t flags = kbd_lock();
    if (scancode && scancode < 0x80) seen = true;
    if (scancode == 0xE0) {
        extended = true;
        kbd_unlock(flags);
        return;
    }

    if (scancode & 0x80) {
        uint8_t key = scancode & 0x7F;
        switch (key) {
            case 0x2A: lshift = false; break;
            case 0x36: rshift = false; break;
            case 0x1D: if (extended) rctrl = false; else lctrl = false; break;
            case 0x38: if (extended) ralt  = false; else lalt  = false; break;
        }
        extended = false;
        kbd_unlock(flags);
        return;
    }

    switch (scancode) {
        case 0x2A: lshift = true;  break;
        case 0x36: rshift = true;  break;
        case 0x1D: if (extended) rctrl = true; else lctrl = true; break;
        case 0x38: if (extended) ralt  = true; else lalt  = true; break;
        case 0x3A: capslock = !capslock; break;

        case 0x48: if (extended) kbd_buf_put(KEY_UP);    break;
        case 0x50: if (extended) kbd_buf_put(KEY_DOWN);  break;
        case 0x4B: if (extended) kbd_buf_put(KEY_LEFT);  break;
        case 0x4D: if (extended) kbd_buf_put(KEY_RIGHT); break;
        case 0x47: if (extended) kbd_buf_put(KEY_HOME);     break;
        case 0x4F: if (extended) kbd_buf_put(KEY_END);      break;
        case 0x49: if (extended) kbd_buf_put(KEY_PAGEUP);   break;
        case 0x51: if (extended) kbd_buf_put(KEY_PAGEDOWN); break;
        case 0x53: if (extended) kbd_buf_put(KEY_DELETE);   break;

        case 0x3B: kbd_buf_put(KEY_F1);  break;
        case 0x3C: kbd_buf_put(KEY_F2);  break;
        case 0x3D: kbd_buf_put(KEY_F3);  break;
        case 0x3E: kbd_buf_put(KEY_F4);  break;
        case 0x3F: kbd_buf_put(KEY_F5);  break;
        case 0x40: kbd_buf_put(KEY_F6);  break;
        case 0x41: kbd_buf_put(KEY_F7);  break;
        case 0x42: kbd_buf_put(KEY_F8);  break;
        case 0x43: kbd_buf_put(KEY_F9);  break;
        case 0x44: kbd_buf_put(KEY_F10); break;
        case 0x57: kbd_buf_put(KEY_F11); break;
        case 0x58: kbd_buf_put(KEY_F12); break;

        default: {
            bool_t shifted = lshift || rshift;
            if (capslock) {
                char lower = kbd_lower[scancode];
                if (lower >= 'a' && lower <= 'z') shifted = !shifted;
            }
            char c = shifted ? kbd_upper[scancode] : kbd_lower[scancode];
            if (c != 0) {
                /* Ctrl+letter -> ASCII control code (Ctrl+S = 0x13, the
                 * editor's save key, Ctrl+R = 0x12 reload). */
                if (lctrl || rctrl) {
                    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
                    else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
                }
                kbd_buf_put(c);
            }
            break;
        }
    }
    extended = false;
    kbd_unlock(flags);
}

/* Shared 8042 handler for IRQ1 (keyboard) and IRQ12 (mouse).
 * Drains ALL pending bytes and routes them by status bit5 (aux port).
 * IF is already 0 inside the IRQ gate; no cli/sti here. */
static void kbd_irq_handler(registers_t* regs) {
    (void)regs;   /* irq.c sends the EOI after the handler returns */

    for (int i = 0; i < 64 && (inb(KEYBOARD_STATUS_PORT) & 1); ++i) {
        uint8_t s = inb(KEYBOARD_STATUS_PORT);
        uint8_t data = inb(KEYBOARD_DATA_PORT);
        if (s & 0x20) {
            mouse_handle_byte(data);
        } else {
            kbd_process_scancode(data);
        }
    }
}

void keyboard_init(void) {
    seen = false;
    lshift = false; rshift = false;
    lctrl  = false; rctrl  = false;
    lalt   = false; ralt   = false;
    capslock = false;
    extended = false;
    kbd_head = 0;
    kbd_tail  = 0;

    /* Drain any stale data */
    for (int i = 0; i < 64 && (inb(KEYBOARD_STATUS_PORT) & 1); ++i) {
        inb(KEYBOARD_DATA_PORT);
    }

    /* IRQ1 and IRQ12 share the 8042 drain. IRQ12 requires the master's
     * cascade line (IRQ2) to be unmasked as well. */
    irq_register_handler(1, kbd_irq_handler);
    pic_unmask(1);
    pic_unmask(2);
    irq_register_handler(12, kbd_irq_handler);
}

/* Pure polling read — no CLI/STI needed (single task, PIT doesn't preempt) */
char keyboard_getchar(void) {
    uint32_t flags = kbd_lock();  /* remember caller's IF state */
    while (kbd_head == kbd_tail) {
        /* Enable interrupts, halt until any IRQ (wake with IF=1),
         * then re-disable before touching shared state. The 16-bit
         * head/tail read after wake is atomic on x86. */
        __asm__ volatile ("sti; hlt; cli" ::: "memory");
        /* Polling fallback: drain any pending byte ourselves so
         * the loop has a chance to make progress even if IRQs are
         * misrouted. */
        uint8_t s = inb(KEYBOARD_STATUS_PORT);
        if (s & 0x01) {
            uint8_t data = inb(KEYBOARD_DATA_PORT);
            if (s & 0x20) {
                mouse_handle_byte(data);
            } else {
                kbd_process_scancode(data);
            }
        }
    }
    char c = kbd_buffer[kbd_tail];
    kbd_tail = (kbd_tail + 1) % KEYBOARD_BUFFER_SIZE;
    kbd_unlock(flags);  /* restore caller's IF state */
    return c;
}

bool_t keyboard_haschar(void) {
    uint32_t flags = kbd_lock();
    int r = (kbd_head != kbd_tail);
    kbd_unlock(flags);
    return r;
}

char keyboard_peek(void) {
    uint32_t flags = kbd_lock();
    char c = (kbd_head == kbd_tail) ? 0 : kbd_buffer[kbd_tail];
    kbd_unlock(flags);
    return c;
}

void keyboard_flush(void) {
    uint32_t flags = kbd_lock();
    kbd_head = 0;
    kbd_tail  = 0;
    kbd_unlock(flags);
}
