/* usb.c - UHCI (Intel PIIX3/PIIX4 USB 1.1) host controller driver.
 *
 * One shared frame list is walked by the controller every millisecond. The
 * control queue runs a setup/data/status TD chain built per request (packets
 * limited by endpoint 0's max packet size), then the HID keyboard's
 * interrupt-IN endpoint is re-armed once per PIT tick.
 */
#include "usb.h"
#include "pci.h"
#include "io.h"
#include "mm.h"
#include "serial.h"
#include "string.h"
#include "keyboard.h"

#define U_CMD       0x00
#define U_STS       0x02
#define U_INTR      0x04
#define U_FRNUM     0x06
#define U_FLBASE    0x08
#define U_SOFMOD    0x0C
#define U_PORT1     0x10
#define U_PORT2     0x12

#define CMD_RUN     0x0001
#define CMD_RESET   0x0002
#define STS_HALT    0x0020

#define PORT_CCS    0x0001
#define PORT_CSC    0x0002
#define PORT_PED    0x0004
#define PORT_PEDC   0x0008
#define PORT_LS     0x0100
#define PORT_RESET  0x0200

#define TD_ACTIVE   0x00800000u
#define TD_IOC      0x01000000u
#define TD_LS       0x04000000u
#define TD_ERR      0x08000000u

#define PID_SETUP   0x2D
#define PID_IN      0x69
#define PID_OUT     0xE1

typedef struct __attribute__((aligned(16))) {
    uint32_t link;
    volatile uint32_t status;
    uint32_t token;
    uint32_t buffer;
    uint32_t sw[4];
} uhci_td_t;

typedef struct __attribute__((aligned(16))) {
    uint32_t link;
    uint32_t element;
    uint32_t r0, r1;
} uhci_qh_t;

#define QH_NEXT(q)  ((uint32_t)(q) | 0x2u)
#define QH_TERM     0x1u

static uint16_t u_io;
static bool_t   usb_ok;
static bool_t   dev_ls;
static uint32_t frame_list[1024] __attribute__((aligned(4096)));
static uhci_qh_t ctrl_qh  __attribute__((aligned(16)));
static uhci_qh_t int_qh   __attribute__((aligned(16)));
static uhci_qh_t idle_qh  __attribute__((aligned(16)));
static uhci_td_t td_pool[12] __attribute__((aligned(16)));
static uhci_td_t int_td   __attribute__((aligned(16)));
static uint8_t   dma[512] __attribute__((aligned(16)));
static uint8_t   int_buf[16] __attribute__((aligned(16)));
static uint8_t   setup_buf[8] __attribute__((aligned(16)));

static uint8_t  dev_addr;
static uint8_t  kbd_ep;
static uint8_t  kbd_maxp;
static uint8_t  kbd_iface;
static uint8_t  int_toggle;
static bool_t   kbd_present;
static uint32_t hid_reports;
static uint32_t dev_count;
static uint16_t port_status;
static uint8_t  last_keys[6];

static uint32_t phys(const void* p) { return mm_virt_to_phys((uint32_t)p); }

static void delay_ms(uint32_t ms) {
    for (uint32_t m = 0; m < ms; m++)
        for (uint32_t i = 0; i < 2000; i++) outb(0x80, 0);
}

/* ---------------- control pipe ---------------- */

static int ctrl_xfer(uint8_t dev, uint8_t maxp, const uint8_t setup[8],
                     uint8_t* data, int len, int in) {
    uint8_t toggle = 1;
    int n = 0;
    memcpy(setup_buf, setup, 8);
    memset(td_pool, 0, sizeof(td_pool));

    /* UHCI encodes the token's max-length field as (length - 1); QEMU
     * decodes it as ((token >> 21) + 1) & 0x7ff. */
    td_pool[0].token = (uint32_t)PID_SETUP | ((uint32_t)dev << 8) |
                       (7u << 21);
    td_pool[0].buffer = phys(setup_buf);
    td_pool[0].status = TD_ACTIVE | (dev_ls ? TD_LS : 0);
    n = 1;

    int off = 0;
    while (off < len && n < 10) {
        int chunk = len - off;
        if (chunk > maxp) chunk = maxp;
        td_pool[n].token = (uint32_t)(in ? PID_IN : PID_OUT) |
                           ((uint32_t)dev << 8) | ((uint32_t)toggle << 19) |
                           ((uint32_t)(chunk - 1) << 21);
        td_pool[n].buffer = phys(data + off);
        td_pool[n].status = TD_ACTIVE | (dev_ls ? TD_LS : 0);
        off += chunk;
        toggle ^= 1;
        n++;
    }

    if (off != len) return -1;
    td_pool[n].token = (0x7ffu << 21) | (uint32_t)(in ? PID_OUT : PID_IN) |
                       ((uint32_t)dev << 8) | (1u << 19);
    td_pool[n].buffer = 0;
    td_pool[n].status = TD_ACTIVE | TD_IOC | (dev_ls ? TD_LS : 0);
    n++;

    for (int i = 0; i < n - 1; i++)
        td_pool[i].link = phys(&td_pool[i + 1]);
    td_pool[n - 1].link = QH_TERM;
    __asm__ volatile ("" ::: "memory");

    ctrl_qh.element = phys(&td_pool[0]);
    __asm__ volatile ("" ::: "memory");

    int done = 0;
    for (int t = 0; t < 300; t++) {
        __asm__ volatile ("" ::: "memory");
        if (!(td_pool[n-1].status & TD_ACTIVE)) { done = 1; break; }
        delay_ms(1);
    }
    ctrl_qh.element = QH_TERM;
    if (!done) return -1;
    if (td_pool[0].status & TD_ERR) {
        char b[12];
        serial_write("[usb] transfer error ");
        u32_to_dec(b, (td_pool[0].status & ~TD_ACTIVE) >> 16);
        serial_write(b); serial_write("\n");
        return -2;
    }
    if (td_pool[n - 1].status & TD_ERR) return -2;

    int got = 0;
    for (int i = 1; i < n - 1; i++) {
        /* QEMU/UHCI store the actual length field as (bytes - 1). */
        got += (int)(((td_pool[i].status & 0x7FF) + 1) & 0x7FF);
        if (td_pool[i].status & TD_ERR) return -3;
    }
    return got;
}

static int usb_get_descriptor(uint8_t dev, uint8_t maxp, uint8_t type,
                              uint8_t index, uint8_t* buf, int len) {
    /* wValue is little-endian: low byte = index, high byte = descriptor type */
    uint8_t s[8] = {0x80, 6, index, type, 0, 0,
                    (uint8_t)len, (uint8_t)(len >> 8)};
    return ctrl_xfer(dev, maxp, s, buf, len, 1);
}

static int usb_set_address(uint8_t dev, uint8_t new_addr) {
    uint8_t s[8] = {0x00, 5, (uint8_t)new_addr, 0, 0, 0, 0, 0};
    return ctrl_xfer(dev, 8, s, 0, 0, 0);
}

static int usb_set_config(uint8_t dev, uint8_t maxp, uint8_t cfg) {
    uint8_t s[8] = {0x00, 9, (uint8_t)cfg, 0, 0, 0, 0, 0};
    return ctrl_xfer(dev, maxp, s, 0, 0, 0);
}

static int usb_set_protocol(uint8_t dev, uint8_t maxp, uint8_t iface) {
    uint8_t s[8] = {0x21, 0x0B, 0, 0, iface, 0, 0, 0};
    return ctrl_xfer(dev, maxp, s, 0, 0, 0);
}

static int usb_set_idle(uint8_t dev, uint8_t maxp, uint8_t iface) {
    uint8_t s[8] = {0x21, 0x0A, 0, 0, iface, 0, 0, 0};
    return ctrl_xfer(dev, maxp, s, 0, 0, 0);
}

/* ---------------- ports / enumeration ---------------- */

static int port_reset(uint16_t port) {
    uint16_t v = inw(u_io + port);
    /* Force a clean 0->1 edge on the reset bit (PED is kept by writing it
     * back; writing 0 would disable the port). */
    outw(u_io + port, (uint16_t)((v & ~PORT_RESET) | PORT_CSC | PORT_PEDC));
    delay_ms(5);
    v = inw(u_io + port);
    outw(u_io + port, (uint16_t)((v | PORT_RESET) & ~(PORT_CSC | PORT_PEDC)));
    delay_ms(60);
    v = inw(u_io + port);
    outw(u_io + port, (uint16_t)((v & ~PORT_RESET) | PORT_PED | PORT_CSC |
                                 PORT_PEDC));
    delay_ms(20);
    uint16_t p = 0;
    for (int i = 0; i < 100; i++) {
        p = inw(u_io + port);
        if (p & PORT_PED) break;
        delay_ms(1);
    }
    port_status = p;
    dev_ls = (p & PORT_LS) ? true : false;
    return (p & PORT_CCS) ? 1 : 0;
}

static void hid_key(uint8_t usage, uint8_t mods, char* out, int* n) {
    uint8_t shift = (mods & 0x22) ? 1 : 0;
    char c = 0;
    if (usage >= 0x04 && usage <= 0x1D) {
        c = (char)('a' + (usage - 0x04));
        if (mods & 0x11) c = (char)(usage - 3); /* either Ctrl */
        else if (shift) c = (char)(c - 'a' + 'A');
    } else if (usage >= 0x3A && usage <= 0x45) {
        c = (char)(KEY_F1 + usage - 0x3A);
    } else if (usage >= 0x4A && usage <= 0x52) {
        static const uint8_t nav[] = {
            KEY_HOME, KEY_PAGEUP, KEY_DELETE, KEY_END, KEY_PAGEDOWN,
            KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP
        };
        c = (char)nav[usage - 0x4A];
    } else if (usage >= 0x1E && usage <= 0x27) {
        static const char plain[] = "1234567890";
        static const char sym[]   = "!@#$%^&*()";
        c = shift ? sym[usage - 0x1E] : plain[usage - 0x1E];
    } else {
        switch (usage) {
        case 0x29: c = KEY_ESC; break;
        case 0x58: case 0x28: c = '\n'; break;
        case 0x2A: c = '\b'; break;
        case 0x2B: c = '\t'; break;
        case 0x2C: c = ' '; break;
        case 0x2D: c = shift ? '_' : '-'; break;
        case 0x2E: c = shift ? '+' : '='; break;
        case 0x2F: c = shift ? '{' : '['; break;
        case 0x30: c = shift ? '}' : ']'; break;
        case 0x31: c = shift ? '|' : '\\'; break;
        case 0x33: c = shift ? ':' : ';'; break;
        case 0x34: c = shift ? '"' : '\''; break;
        case 0x35: c = shift ? '~' : '`'; break;
        case 0x36: c = shift ? '<' : ','; break;
        case 0x37: c = shift ? '>' : '.'; break;
        case 0x38: c = shift ? '?' : '/'; break;
        default: break;
        }
    }
    if (c) out[(*n)++] = c;
}

static void usb_handle_report(const uint8_t* r, int len) {
    if (len < 3) return;
    uint8_t mods = r[0];
    uint8_t keys[6];
    for (int i = 0; i < 6; i++)
        keys[i] = (uint8_t)((i + 2 < len) ? r[i + 2] : 0);
    char buf[8];
    int n = 0;
    for (int i = 0; i < 6; i++) {
        uint8_t k = keys[i];
        if (!k) continue;
        int was = 0;
        for (int j = 0; j < 6; j++) if (last_keys[j] == k) was = 1;
        if (!was) hid_key(k, mods, buf, &n);
    }
    for (int i = 0; i < 6; i++) last_keys[i] = keys[i];
    for (int i = 0; i < n; i++) keyboard_push_char(buf[i]);
    if (n) hid_reports++;
}

static void usb_arm_interrupt(void) {
    int_td.link = QH_TERM;
    int_td.status = TD_ACTIVE | TD_IOC | (dev_ls ? TD_LS : 0);
    int_td.token = (uint32_t)PID_IN | ((uint32_t)dev_addr << 8) |
                   ((uint32_t)kbd_ep << 15) |
                   ((uint32_t)int_toggle << 19) |
                   ((uint32_t)(kbd_maxp - 1) << 21);
    int_td.buffer = phys(int_buf);
    memset(int_buf, 0, sizeof(int_buf));
    __asm__ volatile ("" ::: "memory");
    int_qh.element = phys(&int_td);
}

static void parse_config(const uint8_t* cfg, int len) {
    int off = 0;
    bool_t boot_keyboard = false;
    while (off + 2 <= len) {
        uint8_t dlen = cfg[off];
        uint8_t dtype = cfg[off + 1];
        if (dlen < 2 || off + dlen > len) break;
        if (dtype == 4 && dlen >= 9) {
            boot_keyboard = cfg[off+5] == 3 && cfg[off+6] == 1 && cfg[off+7] == 1;
            if (boot_keyboard) kbd_iface = cfg[off+2];
        } else if (dtype == 5 && dlen >= 7) {
            uint8_t addr = cfg[off + 2];
            uint8_t attr = cfg[off + 3];
            uint16_t mps = (uint16_t)(cfg[off + 4] | (cfg[off + 5] << 8));
            if (boot_keyboard && (attr & 3) == 3 && (addr & 0x80) && (addr & 15) && mps >= 8 && mps <= 64) {
                kbd_ep = (uint8_t)(addr & 0x0F);
                kbd_maxp = (uint8_t)(mps & 0x7FF);
                if (kbd_maxp > 8) kbd_maxp = 8;
                kbd_present = true;
                return;
            }
        }
        off += dlen;
    }
}

static bool_t enumerate_port(uint16_t port) {
    if (!port_reset(port)) {
        serial_write("[usb] port: no device\n");
        return false;
    }
    port_status = inw(u_io + port);
    dev_ls = (port_status & PORT_LS) ? true : false;
    { char h[5]; const char* hex = "0123456789abcdef";
      uint16_t p = inw(u_io + port);
      for (int i = 0; i < 4; i++) h[i] = hex[(p >> (12 - i * 4)) & 0xF];
      h[4] = 0; serial_write("[usb] port=0x"); serial_write(h);
      serial_write(dev_ls ? " (low speed)\n" : " (full speed)\n"); }

    /* Firmware may already have addressed the device; find the address that
     * answers, then move it to address 1. */
    uint8_t found = 0xFF;
    for (uint8_t a = 0; a < 4; a++) {
        int got = usb_get_descriptor(a, 8, 1, 0, dma, 8);
        if (got >= 8) { found = a; break; }
    }
    if (found == 0xFF) {
        serial_write("[usb] device does not answer control requests\n");
        return false;
    }
    { char b[12]; serial_write("[usb] control at address ");
      u32_to_dec(b, found); serial_write(b); serial_write("\n"); }
    if (found != 1) {
        if (usb_set_address(found, 1) < 0) return false;
        delay_ms(10);
    }
    dev_addr = 1;

    uint8_t desc[18];
    int n = usb_get_descriptor(dev_addr, 8, 1, 0, desc, 18);
    { char b[12]; serial_write("[usb] device descriptor ");
      u32_to_dec(b, (uint32_t)n); serial_write(b); serial_write(" bytes\n"); }
    if (n < 18 || desc[1] != 1) return false;
    uint8_t maxp = desc[7] ? desc[7] : 8;

    uint16_t vid = (uint16_t)(desc[8] | (desc[9] << 8));
    uint16_t pid = (uint16_t)(desc[10] | (desc[11] << 8));
    serial_write("[usb] id ");
    { char h[10]; const char* hex = "0123456789abcdef";
      for (int i = 0; i < 8; i++) h[i] = 0;
      for (int i = 0; i < 4; i++) h[i] = hex[(vid >> (12 - i * 4)) & 0xF];
      h[4] = ':';
      for (int i = 0; i < 4; i++) h[5 + i] = hex[(pid >> (12 - i * 4)) & 0xF];
      h[9] = 0; serial_write(h); serial_write("\n"); }

    if (usb_get_descriptor(dev_addr, maxp, 2, 0, dma, 9) < 9) return false;
    int total = dma[2] | (dma[3] << 8);
    if (total < 9 || total > (int)sizeof(dma)) return false;
    memset(dma, 0, sizeof(dma));
    if (usb_get_descriptor(dev_addr, maxp, 2, 0, dma, total) != total) return false;
    if (usb_set_config(dev_addr, maxp, dma[5]) < 0) return false;
    parse_config(dma, total);
    delay_ms(10);

    if (kbd_present) {
        usb_set_protocol(dev_addr, maxp, kbd_iface);
        usb_set_idle(dev_addr, maxp, kbd_iface);
        int_toggle = 0;
        usb_arm_interrupt();
        serial_write("[usb] HID boot keyboard ready\n");
    }
    dev_count++;
    return true;
}

bool_t usb_init(void) {
    uint8_t bus = 0, slot = 0, func = 0;
    if (!pci_find(0x8086, 0x7020, &bus, &slot, &func) &&
        !pci_find(0x8086, 0x7112, &bus, &slot, &func)) {
        serial_write("[usb] no UHCI controller\n");
        return false;
    }
    uint32_t bar = pci_read32(bus, slot, func, 0x20);   /* BAR4 */
    if (!(bar & 1)) return false;
    u_io = (uint16_t)(bar & 0xFFFC);
    pci_enable_io_busmaster(bus, slot, func);

    outw(u_io + U_CMD, 0);
    delay_ms(10);
    outw(u_io + U_CMD, CMD_RESET);
    delay_ms(20);
    outw(u_io + U_CMD, 0);
    outw(u_io + U_STS, 0x003F);
    outw(u_io + U_INTR, 0);
    outw(u_io + U_FRNUM, 0);
    outw(u_io + U_SOFMOD, 64);

    memset(&idle_qh, 0, sizeof(idle_qh));
    idle_qh.link = QH_TERM;
    idle_qh.element = QH_TERM;
    memset(&ctrl_qh, 0, sizeof(ctrl_qh));
    ctrl_qh.link = QH_NEXT(phys(&int_qh));
    ctrl_qh.element = QH_TERM;
    memset(&int_qh, 0, sizeof(int_qh));
    int_qh.link = QH_NEXT(phys(&idle_qh));
    int_qh.element = QH_TERM;
    for (int i = 0; i < 1024; i++)
        frame_list[i] = phys(&ctrl_qh) | 0x2u;

    outl(u_io + U_FLBASE, phys(frame_list));
    outw(u_io + U_CMD, CMD_RUN);
    delay_ms(20);
    if (inw(u_io + U_STS) & STS_HALT) {
        serial_write("[usb] controller halted\n");
        return false;
    }

    usb_ok = true;
    enumerate_port(U_PORT1);
    if (!dev_count) enumerate_port(U_PORT2);

    serial_write("[usb] UHCI initialized");
    if (kbd_present) serial_write(", HID keyboard");
    serial_write("\n");
    return true;
}

void usb_tick(void) {
    if (!usb_ok || !kbd_present) return;
    uint32_t st = int_td.status;
    if (st & TD_ACTIVE) return;
    int len = (int)(((st & 0x7FF) + 1) & 0x7FF);
    if (!(st & TD_ERR) && len >= 3 && len <= (int)kbd_maxp)
        usb_handle_report(int_buf, len);
    int_toggle ^= 1;
    usb_arm_interrupt();
}

bool_t usb_present(void) { return usb_ok; }
int    usb_devices(void) { return (int)dev_count; }
uint32_t usb_reports(void) { return hid_reports; }
uint32_t usb_port_status(void) { return port_status; }
const char* usb_vendor(void) {
    if (kbd_present) return "HID keyboard";
    return dev_count ? "device" : "none";
}
