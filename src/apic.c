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
#include "mm.h"
#include "io.h"
#include "serial.h"
#include "string.h"

#define APIC_MMIO    0xE2000000u
#define IOAPIC_MMIO  0xE2100000u

#define LAPIC_ID     0x020
#define LAPIC_SVR    0x0F0
#define LAPIC_ICR_LO 0x300
#define LAPIC_ICR_HI 0x310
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

static void delay_ms(uint32_t ms) {
    for (uint32_t m = 0; m < ms; m++)
        for (uint32_t i = 0; i < 20000; i++) outb(0x80, 0);
}

/* Parked AP body: record arrival, then keep a heartbeat visible to the BSP. */
void ap_entry(uint32_t index) {
    if (index < AP_MAX) {
        ap_spin[index] = 1;
        ap_online++;
    }
    for (;;) {
        if (index < AP_MAX) ap_spin[index]++;
        __asm__ volatile ("pause");
    }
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
                                 ap_ids, AP_MAX, &ap_id_count);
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
uint32_t smp_ap_online(void) { return ap_online; }
uint32_t smp_ap_spin(int index) {
    return (index >= 0 && index < AP_MAX) ? ap_spin[index] : 0;
}
int smp_ap_ids(uint8_t* out, int max) {
    int n = 0;
    for (int i = 0; i < ap_id_count && n < max; i++) {
        if (ap_ids[i] == bsp_id) continue;
        out[n++] = ap_ids[i];
    }
    return n;
}
