/* audio.c - Intel 82801AA AC'97 (QEMU "AC97") PCM playback.
 *
 * BAR0 is the native audio mixer (NAM), BAR1 the bus master (NABM). The
 * codec is put into 48kHz stereo, a 32-entry descriptor list is pointed at a
 * static 64KB buffer, and the bus master loops the list (it wraps back to
 * descriptor 0 after LVI). The tone itself is a square wave generated at
 * 440Hz; `sound` starts it, `sound off` stops it.
 */
#include "audio.h"
#include "pci.h"
#include "io.h"
#include "mm.h"
#include "serial.h"
#include "string.h"

#define AC97_VENDOR 0x8086
#define AC97_DEVICE 0x2415

/* NAM (mixer) registers */
#define NAM_RESET   0x00
#define NAM_MASTER  0x02
#define NAM_PCMOUT  0x18
#define NAM_PCMRATE 0x2C

/* NABM (bus master) registers, PCM-out channel */
#define NABM_GLOB_CNT 0x2C
#define NABM_GLOB_STA 0x30
#define PO_BDBAR      0x10
#define PO_LVI        0x15
#define PO_SR         0x16
#define PO_CR         0x1B

#define PO_CR_RPBM    0x01
#define GLOB_STA_PCR  0x00000100u   /* primary codec ready */

#define DESC_COUNT    32
#define DESC_BYTES    2048
#define BUF_BYTES     (DESC_COUNT * DESC_BYTES)     /* 64KB = ~0.34s @48k */
#define TONE_HZ       440
#define TONE_RATE     48000
#define TONE_AMP      4000

typedef struct __attribute__((packed)) {
    uint32_t addr;
    uint16_t len;
    uint16_t flags;
} ac97_desc_t;

static uint16_t nam_io, nabm_io;
static bool_t   audio_ok;
static bool_t   tone_on;
static ac97_desc_t descs[DESC_COUNT] __attribute__((aligned(16)));
static uint8_t  pcm_buf[BUF_BYTES] __attribute__((aligned(4096)));

static void pcm_fill_tone(void) {
    /* 16-bit signed stereo; a square wave is cheap and unambiguous. */
    const int period = TONE_RATE / TONE_HZ;         /* 109 samples */
    int16_t* s = (int16_t*)pcm_buf;
    for (int i = 0; i < BUF_BYTES / 2; i++) {
        int frame = i / 2;
        int16_t v = ((frame % period) < period / 2) ? (int16_t)TONE_AMP
                                                    : (int16_t)-TONE_AMP;
        s[i] = v;
    }
}

bool_t audio_init(void) {
    uint8_t bus = 0, slot = 0, func = 0;
    if (!pci_find(AC97_VENDOR, AC97_DEVICE, &bus, &slot, &func)) return false;

    uint32_t bar0 = pci_read32(bus, slot, func, 0x10);
    uint32_t bar1 = pci_read32(bus, slot, func, 0x14);
    if (!(bar0 & 1) || !(bar1 & 1)) return false;   /* need I/O BARs */
    nam_io  = (uint16_t)(bar0 & 0xFFFC);
    nabm_io = (uint16_t)(bar1 & 0xFFFC);
    pci_enable_io_busmaster(bus, slot, func);

    /* Cold reset the codec, then wait for the primary codec to come back. */
    outl(nabm_io + NABM_GLOB_CNT, 0x00000002u);
    for (uint32_t n = 0; n < 10000; n++) outb(0x80, 0);
    outl(nabm_io + NABM_GLOB_CNT, 0);
    bool_t ready = false;
    for (uint32_t n = 0; n < 100000; n++) {
        if (inl(nabm_io + NABM_GLOB_STA) & GLOB_STA_PCR) { ready = true; break; }
        outb(0x80, 0);
    }
    if (!ready) return false;

    outw(nam_io + NAM_RESET, 0x0001);               /* warm reset, self-clear */
    for (uint32_t n = 0; n < 10000; n++) outb(0x80, 0);

    outw(nam_io + NAM_MASTER, 0x0000);              /* 0dB, unmuted */
    outw(nam_io + NAM_PCMOUT, 0x0000);              /* PCM out 0dB */
    outw(nam_io + NAM_PCMRATE, TONE_RATE);

    pcm_fill_tone();
    uint32_t bdBuf = mm_virt_to_phys((uint32_t)pcm_buf);
    for (int i = 0; i < DESC_COUNT; i++) {
        descs[i].addr = bdBuf + (uint32_t)i * DESC_BYTES;
        descs[i].len = DESC_BYTES;
        descs[i].flags = (i == DESC_COUNT - 1) ? 0x4000 : 0;  /* BUP on last */
    }

    outb(nabm_io + PO_CR, 0);
    outl(nabm_io + PO_BDBAR, mm_virt_to_phys((uint32_t)descs));
    outb(nabm_io + PO_LVI, DESC_COUNT - 1);
    outw(nabm_io + PO_SR, 0x001C);                  /* clear status bits */

    audio_ok = true;
    serial_write("[audio] AC97 ready (48kHz stereo)\n");
    return true;
}

bool_t audio_present(void) { return audio_ok; }
bool_t audio_is_playing(void) { return tone_on; }

void audio_play_tone(void) {
    if (!audio_ok) return;
    outb(nabm_io + PO_CR, 0);                       /* stop before re-arm */
    outl(nabm_io + PO_BDBAR, mm_virt_to_phys((uint32_t)descs));
    outb(nabm_io + PO_LVI, DESC_COUNT - 1);
    outw(nabm_io + PO_SR, 0x001C);
    outb(nabm_io + PO_CR, PO_CR_RPBM);
    tone_on = true;
    serial_write("[audio] tone playing\n");
}

void audio_stop(void) {
    if (!audio_ok) return;
    outb(nabm_io + PO_CR, 0);
    tone_on = false;
    serial_write("[audio] tone stopped\n");
}

/* Called from the PIT tick: the bus master halts at LVI (it does not wrap on
 * its own), so re-arm the descriptor list as soon as DCH is seen. */
void audio_tick(void) {
    if (!audio_ok || !tone_on) return;
    if (!(inb(nabm_io + PO_SR) & 0x01)) return;      /* still streaming */
    outb(nabm_io + PO_CR, 0);
    outw(nabm_io + PO_SR, 0x001C);
    outl(nabm_io + PO_BDBAR, mm_virt_to_phys((uint32_t)descs));
    outb(nabm_io + PO_LVI, DESC_COUNT - 1);
    outb(nabm_io + PO_CR, PO_CR_RPBM);
}

/* Diagnostics: bus-master control/status and the DMA read position. */
void audio_status(void) {
    if (!audio_ok) {
        serial_write("[audio] status: absent\n");
        return;
    }
    char b[12];
    serial_write("[audio] cr=");
    u32_to_dec(b, inb(nabm_io + PO_CR));
    serial_write(b);
    serial_write(" sr=");
    u32_to_dec(b, inw(nabm_io + PO_SR));
    serial_write(b);
    serial_write(" civ=");
    u32_to_dec(b, inb(nabm_io + 0x14));
    serial_write(b);
    serial_write(" picb=");
    u32_to_dec(b, inw(nabm_io + 0x18));
    serial_write(b);
    serial_write(" sta=");
    u32_to_dec(b, inl(nabm_io + NABM_GLOB_STA));
    serial_write(b);
    serial_write("\n");
}
