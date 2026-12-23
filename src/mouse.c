#include "mouse.h"
#include "io.h"

/* PS/2 controller (8042) ports */
#define PS2_STATUS 0x64
#define PS2_DATA   0x60
#define PS2_CMD    0x64

/* Virtual screen pixels: 640x400 so cells are 8x16. */
#define MOUSE_MAX_X 639
#define MOUSE_MAX_Y 399

static volatile int px = 320, py = 352;   /* cell 40,22: empty desktop strip */
static volatile int8_t btn_l, btn_r, btn_m;

static uint8_t packet[3];
static int pidx;

static bool_t detected;
bool_t mouse_present(void) { return detected; }

static bool_t ps2_write(uint16_t port, uint8_t value) {
    for (int i = 0; i < 100000; ++i) {
        if (!(inb(PS2_STATUS) & 2)) {
            outb(port, value);
            return true;
        }
    }
    return false;
}

static bool_t ps2_read(bool_t aux, uint8_t* value) {
    for (int i = 0; i < 100000; ++i) {
        uint8_t status = inb(PS2_STATUS);
        if (!(status & 1)) continue;
        uint8_t data = inb(PS2_DATA);
        if (status & 0xC0) return false;
        if (!!(status & 0x20) != aux) continue;
        *value = data;
        return true;
    }
    return false;
}

static bool_t mouse_cmd(uint8_t c) {
    for (int retry = 0; retry < 3; ++retry) {
        uint8_t ack;
        if (!ps2_write(PS2_CMD, 0xD4) || !ps2_write(PS2_DATA, c) ||
            !ps2_read(true, &ack)) return false;
        if (ack == 0xFA) return true;
        if (ack != 0xFE) break;
    }
    return false;
}

bool_t mouse_init(void) {
    detected = false;
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & 1); ++i) (void)inb(PS2_DATA);
    pidx = 0;
    btn_l = btn_r = btn_m = 0;
    px = 320; py = 352;
    uint8_t cmd;
    if (!ps2_write(PS2_CMD, 0xA8) || !ps2_write(PS2_CMD, 0x20) ||
        !ps2_read(false, &cmd)) return false;
    cmd = (cmd | 3) & (uint8_t)~0x20;
    if (!ps2_write(PS2_CMD, 0x60) || !ps2_write(PS2_DATA, cmd)) return false;
    detected = mouse_cmd(0xF6) && mouse_cmd(0xF4);
    return detected;
}

void mouse_handle_byte(uint8_t data) {
    /* First packet byte must have bit3 set (sync). */
    if (pidx == 0 && !(data & 0x08)) return;

    packet[pidx++] = data;
    if (pidx < 3) return;
    pidx = 0;

    uint8_t flags = packet[0];

    /* dx/dy are 9-bit two's-complement; bits 6/7 signal overflow. */
    int dx = (int)packet[1] - ((flags & 0x10) ? 256 : 0);
    int dy = (int)packet[2] - ((flags & 0x20) ? 256 : 0);

    if (!(flags & 0xC0)) {
        /* PS/2 +y is up, screen y grows down. Scale 2x for reachability
         * on a 640x400 virtual screen. */
        px += dx * 2;
        py -= dy * 2;
        if (px < 0) px = 0;
        if (px > MOUSE_MAX_X) px = MOUSE_MAX_X;
        if (py < 0) py = 0;
        if (py > MOUSE_MAX_Y) py = MOUSE_MAX_Y;
    }

    btn_l = (flags & 0x01) ? 1 : 0;
    btn_r = (flags & 0x02) ? 1 : 0;
    btn_m = (flags & 0x04) ? 1 : 0;
}

mouse_state_t mouse_get_state(void) {
    mouse_state_t s;
    s.x = (int16_t)(px / 8);
    s.y = (int16_t)(py / 16);
    s.btn_left = btn_l;
    s.btn_right = btn_r;
    s.btn_middle = btn_m;
    return s;
}

void mouse_get_pixels(int* x, int* y) {
    if (x) *x = px;
    if (y) *y = py;
}
