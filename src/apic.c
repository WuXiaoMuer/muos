/* apic.c - local APIC + I/O APIC discovery and application-processor startup.
 *
 * The BSP keeps using the legacy PIC for its own devices (timer, keyboard,
 * mouse, NIC). What this module adds is the APIC fabric itself: LAPIC mapped
 * and enabled, I/O APIC identified, and every processor listed as enabled in
 * the ACPI MADT started with the INIT-SIPI-SIPI sequence. APs jump through a
 * real-mode trampoline (ap_boot.s) into ap_entry() and park in a spin loop
 * that bumps a per-AP heartbeat, which `cpus` prints.
 */
#include "apic.h"
#include "acpi.h"
#include "idt.h"
#include "mm.h"
#include "io.h"
#include "pic.h"
#include "serial.h"
#include "string.h"

#define APIC_MMIO    0xE2000000u
#define IOAPIC_MMIO  0xE2100000u

#define LAPIC_ID     0x020
#define LAPIC_SVR    0x0F0
#define LAPIC_EOI    0x0B0
#define LAPIC_ICR_LO 0x300
#define LAPIC_ICR_HI 0x310
#define LAPIC_TIMER_LVT  0x320
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_DIV  0x3E0
#define AP_TIMER_VECTOR  0x40u
#define LAPIC_DEFAULT_PHYS 0xFEE00000u
#define IOAPIC_DEFAULT_PHYS 0xFEC00000u

#define TRAMPOLINE_PHYS 0x8000u
#define PARAM_PHYS      0x7F00u

extern uint8_t ap_trampoline_start[];
extern uint8_t ap_trampoline_end[];

static volatile uint32_t* lapic;
static volatile uint32_t* ioapic;
static bool_t   smp_ok;
static uint32_t lapic_phys, ioapic_phys;
static uint32_t bsp_id;
static int      cpu_total = 1;
static volatile uint32_t ap_online;
static volatile uint32_t ap_spin[AP_MAX];
static volatile uint32_t ap_ticks[AP_MAX];
static uint8_t  ap_ids[AP_MAX];
static int      ap_id_count;

static void cpuid(uint32_t leaf, uint32_t* a, uint32_t* b,
                  uint32_t* c, uint32_t* d) {
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                              : "a"(leaf), "c"(0));
}

static uint32_t lapic_read(uint32_t off) { return lapic[off >> 2]; }
static void lapic_write(uint32_t off, uint32_t v) { lapic[off >> 2] = v; }

static uint32_t ioapic_read(uint32_t reg) {
    ioapic[0] = reg;
    return ioapic[4];
}

static void ioapic_write(uint32_t reg, uint32_t val) {
    ioapic[0] = reg;
    ioapic[4] = val;
}

/* ---- IRQ routing through the I/O APIC (BSP vector 0x20+n) ---- */

static acpi_iso_t isos[16];
static int      iso_count;
static uint32_t ioapic_pins;
static bool_t   ioapic_ok;

static uint32_t gsi_for(uint8_t irq, uint16_t* flags) {
    for (int i = 0; i < iso_count; i++) {
        if (isos[i].irq == irq) {
            *flags = isos[i].flags;
            return isos[i].gsi;
        }
    }
    *flags = 0;
    return irq;
}

/* Program one redirection entry.  MADT overrides win; otherwise ISA IRQs
 * (0-8, 12, 14, 15) are edge/active-high and PCI INTA-D (9-11) are
 * level/active-low, which is how QEMU wires them. */
static void ioapic_route_irq(uint8_t irq) {
    uint16_t flags;
    uint32_t pin = gsi_for(irq, &flags);
    if (pin > ioapic_pins) return;
    int low = ((flags & 3u) == 3u);
    int level = (((flags >> 2) & 3u) == 3u);
    if (flags == 0) {
        low = (irq >= 9 && irq <= 11);
        level = low;
    }
    uint32_t v = 0x20u + irq;               /* same vectors as the PIC */
    if (low) v |= 1u << 13;
    if (level) v |= 1u << 15;
    ioapic_write(0x10 + pin * 2, v);
    ioapic_write(0x10 + pin * 2 + 1, (bsp_id & 0xFFu) << 24);
}

static void ioapic_route_all(void) {
    if (!ioapic) return;
    uint32_t ver = ioapic_read(1);
    ioapic_pins = (ver >> 16) & 0xFFu;
    if (ioapic_pins < 16) ioapic_pins = 16;
    for (uint8_t irq = 0; irq < 16; irq++) ioapic_route_irq(irq);
    pic_disable();
    ioapic_ok = true;
    uint16_t f0, f1, f11;
    char num[12];
    serial_write("[ioapic] GSI irq0=");
    u32_to_dec(num, gsi_for(0, &f0));
    serial_write(num);
    serial_write(" irq1=");
    u32_to_dec(num, gsi_for(1, &f1));
    serial_write(num);
    serial_write(" irq11=");
    u32_to_dec(num, gsi_for(11, &f11));
    serial_write(num);
    serial_write(" overrides=");
    u32_to_dec(num, (uint32_t)iso_count);
    serial_write(num);
    serial_write("\n");
}

static void delay_ms(uint32_t ms) {
    for (uint32_t m = 0; m < ms; m++)
        for (uint32_t i = 0; i < 20000; i++) outb(0x80, 0);
}

/* Parked AP body: record arrival, enable its own LAPIC timer and idle.
 * The AP shares the BSP page tables and the kernel IDT (idt_load_current). */
void ap_entry(uint32_t index) {
    if (index < AP_MAX) {
        ap_spin[index] = 1;
        ap_online++;
    }
    idt_load_current();
    lapic_write(LAPIC_SVR, lapic_read(LAPIC_SVR) | 0x1FFu);
    lapic_write(LAPIC_TIMER_DIV, 0x3);                 /* divide by 16 */
    lapic_write(LAPIC_TIMER_LVT, 0x00020000u | AP_TIMER_VECTOR); /* periodic */
    lapic_write(LAPIC_TIMER_INIT, 200000u);
    __asm__ volatile ("sti");
    for (;;) {
        __asm__ volatile ("hlt");
        if (index < AP_MAX) ap_spin[index]++;
    }
}

/* Vector 0x40: local APIC timer on some AP; credit the matching CPU slot. */
void ap_timer_irq(void) {
    uint32_t id = lapic_read(LAPIC_ID) >> 24;
    for (int i = 0; i < ap_id_count; i++) {
        if (ap_ids[i] == id) { ap_ticks[i]++; return; }
    }
    if (ap_id_count) ap_ticks[0]++;
}

static void lapic_send(uint8_t dest, uint32_t lo) {
    lapic_write(LAPIC_ICR_HI, (uint32_t)dest << 24);
    lapic_write(LAPIC_ICR_LO, lo);
    for (uint32_t n = 0; n < 1000000; n++) {
        if (!(lapic_read(LAPIC_ICR_LO) & (1u << 12))) break;   /* delivered */
        outb(0x80, 0);
    }
}

static bool_t start_ap(uint8_t id, uint32_t index) {
    volatile uint32_t* par = (volatile uint32_t*)PARAM_PHYS;
    par[0x40 >> 2] = index;                  /* CPU index for ap_entry */

    lapic_send(id, 0x0000C500u);             /* INIT assert (level) */
    delay_ms(10);
    lapic_send(id, 0x00008500u);             /* INIT deassert */
    delay_ms(2);
    lapic_send(id, 0x00000608u);             /* SIPI, vector 8 -> 0x8000 */
    delay_ms(1);
    lapic_send(id, 0x00000608u);             /* second SIPI per spec */

    for (int t = 0; t < 200; t++) {
        if (ap_spin[index]) return true;
        delay_ms(1);
    }
    return false;
}

/* Build the real-mode parameter block the trampoline consumes. */
static void build_params(uint32_t cr3) {
    uint8_t* p = (uint8_t*)PARAM_PHYS;
    memset(p, 0, 0x100);
    uint64_t* gdt = (uint64_t*)p;
    gdt[0] = 0;
    gdt[1] = 0x00CF9A000000FFFFULL;          /* flat 32-bit code, DPL0 */
    gdt[2] = 0x00CF92000000FFFFULL;          /* flat 32-bit data, DPL0 */
    *(uint16_t*)(p + 0x30) = 23;             /* GDTR limit */
    *(uint32_t*)(p + 0x32) = PARAM_PHYS;     /* GDTR base */
    *(uint32_t*)(p + 0x38) = cr3;
    *(uint32_t*)(p + 0x44) = (uint32_t)&ap_entry;
}

bool_t smp_init(void) {
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    if (!(d & (1u << 9))) return false;      /* no local APIC */

    lapic_phys = LAPIC_DEFAULT_PHYS;
    ioapic_phys = 0;
    ap_id_count = 0;
    bool_t madt = acpi_madt_scan(&lapic_phys, &ioapic_phys,
                                 ap_ids, AP_MAX, &ap_id_count,
                                 isos, 16, &iso_count);
    if (!madt) {
        serial_write("[smp] no MADT, single CPU only\n");
        return false;
    }

    if (!mm_map_page(lapic_phys, APIC_MMIO, PAGE_KERNEL | PDE_PCD)) return false;
    lapic = (volatile uint32_t*)APIC_MMIO;
    /* Enable the LAPIC with spurious vector 0xFF. */
    lapic_write(LAPIC_SVR, lapic_read(LAPIC_SVR) | 0x1FFu);
    bsp_id = lapic_read(LAPIC_ID) >> 24;

    if (ioapic_phys) {
        if (mm_map_page(ioapic_phys, IOAPIC_MMIO, PAGE_KERNEL | PDE_PCD)) {
            ioapic = (volatile uint32_t*)IOAPIC_MMIO;
            (void)ioapic_read(1);            /* version / redirection count */
            ioapic_route_all();
            serial_write("[ioapic] ISA IRQs routed, LAPIC EOI\n");
        }
    }

    /* Publish the trampoline and the shared parameter block. */
    uint32_t tsize = (uint32_t)(ap_trampoline_end - ap_trampoline_start);
    if (tsize == 0 || tsize > 0x1000) return false;
    memcpy((void*)TRAMPOLINE_PHYS, ap_trampoline_start, tsize);
    uint32_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    build_params(cr3);

    int started = 0;
    for (int i = 0; i < ap_id_count && started < AP_MAX; i++) {
        if (ap_ids[i] == bsp_id) continue;
        uint8_t* stack = mm_alloc_pages(2);
        if (!stack) break;
        *(uint32_t*)(PARAM_PHYS + 0x3C) = (uint32_t)stack + 8192 - 16;
        if (start_ap(ap_ids[i], (uint32_t)started)) {
            started++;
        } else {
            serial_write("[smp] AP start failed\n");
        }
    }

    cpu_total = 1 + started;
    smp_ok = (started > 0);
    char num[12];
    serial_write("[smp] ");
    u32_to_dec(num, (uint32_t)started);
    serial_write(num);
    serial_write(" AP(s) online, BSP LAPIC id ");
    u32_to_dec(num, bsp_id);
    serial_write(num);
    serial_write(", total CPUs ");
    u32_to_dec(num, (uint32_t)cpu_total);
    serial_write(num);
    serial_write(smp_ok ? "\n[smp] SMP-OK\n" : "\n");
    return smp_ok;
}

bool_t smp_present(void) { return smp_ok; }
int      smp_cpus(void) { return cpu_total; }
uint32_t smp_bsp_id(void) { return bsp_id; }
uint32_t smp_lapic_base(void) { return lapic_phys; }
uint32_t smp_ioapic_base(void) { return ioapic_phys; }
bool_t   ioapic_routed(void) { return ioapic_ok; }
void     lapic_eoi(void) {
    if (lapic) lapic_write(LAPIC_EOI, 0);
}
uint32_t smp_ap_online(void) { return ap_online; }
uint32_t smp_ap_spin(int index) {
    return (index >= 0 && index < AP_MAX) ? ap_spin[index] : 0;
}
uint32_t smp_ap_ticks(int index) {
    int n = 0;
    for (int i = 0; i < ap_id_count; i++) {
        if (ap_ids[i] == bsp_id) continue;
        if (n == index) return ap_ticks[i];
        n++;
    }
    return 0;
}
int smp_ap_ids(uint8_t* out, int max) {
    int n = 0;
    for (int i = 0; i < ap_id_count && n < max; i++) {
        if (ap_ids[i] == bsp_id) continue;
        out[n++] = ap_ids[i];
    }
    return n;
}
