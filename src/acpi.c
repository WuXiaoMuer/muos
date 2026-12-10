/* acpi.c - tiny ACPI table walker + S5 shutdown, reset and MADT inventory.
 *
 * RSDP search (EBDA / 0xE0000), RSDT/XSDT walk to the FADT (PM1a control)
 * and to the MADT (local APIC base, I/O APIC, enabled CPU list). SLP_TYPa is
 * assumed to be 5 (QEMU uses 5); when no FADT is found the common QEMU ports
 * 0x604 / 0xB004 are used as fallback.
 */
#include "acpi.h"
#include "string.h"
#include "io.h"
#include "serial.h"
#include "mm.h"

static bool_t   present;
static uint16_t pm1a_cnt;
static uint32_t fadt_addr;
static uint32_t rsdt_addr_s;
static uint32_t rsdt_len_s;
static bool_t   rsdt_is64;

/* Standard ACPI system description table header: 36 bytes. */
typedef struct {
    char     sig[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    uint8_t  oem_id[6];
    uint8_t  oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed)) sdt_header_t;

typedef struct {
    sdt_header_t h;
    uint32_t firmware_ctrl;
    uint32_t dsdt;
    uint8_t  reserved0;
    uint8_t  preferred_pm_profile;
    uint16_t sci_int;
    uint32_t smi_cmd;
    uint8_t  acpi_enable;
    uint8_t  acpi_disable;
    uint8_t  s4bios_req;
    uint8_t  pstate_cnt;
    uint32_t pm1a_evt_blk;
    uint32_t pm1b_evt_blk;
    uint32_t pm1a_cnt_blk;
    uint32_t pm1b_cnt_blk;
} __attribute__((packed)) fadt_prefix_t;

/* ACPI tables live outside the usable-RAM identity map (SeaBIOS puts them in
 * the reserved tail just under the top of RAM, e.g. 0x0FFE2384 with 256MB).
 * Map the pages they span on demand instead of refusing to read them. */
static bool_t ram_ok(uint32_t p, uint32_t need) {
    if (p < 0x1000 || p + need < p) return false;
    uint32_t top = mm_get_total_pages() * PAGE_SIZE;
    uint32_t start = p & ~0xFFFu;
    uint32_t end = (p + need + 0xFFFu) & ~0xFFFu;
    for (uint32_t a = start; a < end; a += PAGE_SIZE) {
        if (mm_virt_to_phys(a)) continue;           /* already mapped */
        if (!mm_map_page(a, a, PAGE_KERNEL) && !(top && a < top)) return false;
    }
    return true;
}

static bool_t sum_ok(const uint8_t* p, uint32_t len) {
    uint8_t s = 0;
    for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + p[i]);
    return s == 0;
}

static uint32_t rsdp_search(void) {
    uint16_t ebda_seg = *(volatile uint16_t*)0x40E;
    uint32_t ebda = (uint32_t)ebda_seg << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000) {
        for (uint32_t p = ebda; p < ebda + 1024; p += 16) {
            if (memcmp((const void*)p, "RSD PTR ", 8) == 0 &&
                sum_ok((const uint8_t*)p, 20))
                return p;
        }
    }
    for (uint32_t p = 0xE0000; p < 0x100000; p += 16) {
        if (memcmp((const void*)p, "RSD PTR ", 8) == 0 &&
            sum_ok((const uint8_t*)p, 20))
            return p;
    }
    return 0;
}

/* i-th table pointer in the RSDT (4-byte entries) or XSDT (8-byte). */
static uint32_t sdt_entry(uint32_t i) {
    uint32_t base = rsdt_addr_s + (uint32_t)sizeof(sdt_header_t);
    if (rsdt_is64) {
        uint32_t lo = *(volatile uint32_t*)(base + i * 8);
        uint32_t hi = *(volatile uint32_t*)(base + i * 8 + 4);
        return hi ? 0 : lo;
    }
    return *(volatile uint32_t*)(base + i * 4);
}

static uint32_t sdt_count(void) {
    if (rsdt_len_s < sizeof(sdt_header_t)) return 0;
    return (rsdt_len_s - (uint32_t)sizeof(sdt_header_t)) /
           (rsdt_is64 ? 8u : 4u);
}

bool_t acpi_init(void) {
    present = false;
    pm1a_cnt = 0;
    fadt_addr = 0;
    rsdt_addr_s = 0;
    rsdt_len_s = 0;
    rsdt_is64 = false;

    /* The UEFI loader leaves the RSDP physical address at 0x6F20 (the VBE
     * descriptor occupies 0x6F00-0x6F1B). BIOS boots leave junk there, so
     * only accept a 16-byte-aligned pointer with a valid signature. */
    uint32_t rsdp = 0;
    uint32_t hint = *(volatile uint32_t*)0x6F20u;
    if (hint && !(hint & 0xFu) && ram_ok(hint, 36) &&
        memcmp((const void*)hint, "RSD PTR ", 8) == 0 &&
        sum_ok((const uint8_t*)hint, 20))
        rsdp = hint;
    if (!rsdp) rsdp = rsdp_search();
    if (!rsdp || !ram_ok(rsdp, 36)) return false;

    uint8_t rev = *(volatile uint8_t*)(rsdp + 15);
    uint32_t rsdt_p = *(volatile uint32_t*)(rsdp + 16);
    if (rev >= 2) {
        uint64_t xsdt = *(volatile uint64_t*)(rsdp + 24);
        if (xsdt && xsdt < 0x100000000ULL) {
            rsdt_p = (uint32_t)xsdt;
            rsdt_is64 = true;
        }
    }
    if (!rsdt_p || (rsdt_p & 0x3u) || !ram_ok(rsdt_p, 36)) return false;

    const sdt_header_t* h = (const sdt_header_t*)rsdt_p;
    bool_t is_xsdt = memcmp(h->sig, "XSDT", 4) == 0;
    if (!is_xsdt && memcmp(h->sig, "RSDT", 4) != 0) return false;
    rsdt_is64 = is_xsdt;
    if (h->length < sizeof(sdt_header_t) || h->length > 0x10000) return false;
    if (!ram_ok(rsdt_p, h->length)) return false;
    rsdt_addr_s = rsdt_p;
    rsdt_len_s = h->length;

    uint32_t n = sdt_count();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t t = sdt_entry(i);
        if (!t || (t & 0x3u) || !ram_ok(t, 64)) continue;
        if (memcmp((const void*)t, "FACP", 4) == 0) {
            fadt_addr = t;
            break;
        }
    }
    if (!fadt_addr) return false;

    const fadt_prefix_t* f = (const fadt_prefix_t*)fadt_addr;
    if (f->h.length < 64 || !ram_ok(fadt_addr, f->h.length)) return false;
    pm1a_cnt = (uint16_t)f->pm1a_cnt_blk;
    present = true;
    serial_write("[acpi] FADT found, PM1a_CNT=");
    { char b[12]; u32_to_dec(b, pm1a_cnt); serial_write(b); }
    serial_write("\n");
    return true;
}

bool_t acpi_present(void) { return present; }
uint16_t acpi_pm1a_control(void) { return pm1a_cnt; }

/* MADT (APIC) inventory: local APIC MMIO base, first I/O APIC base and the
 * APIC ids of enabled processors. Tables must already be walked by
 * acpi_init(); a missing FADT does not prevent this scan. */
bool_t acpi_madt_scan(uint32_t* lapic_base, uint32_t* ioapic_base,
                      uint8_t* apic_ids, int max_ids, int* id_count,
                      acpi_iso_t* iso, int max_iso, int* iso_count) {
    *id_count = 0;
    if (iso_count) *iso_count = 0;
    if (!rsdt_len_s) return false;
    uint32_t n = sdt_count();
    uint32_t madt = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t t = sdt_entry(i);
        if (!t || (t & 0x3u) || !ram_ok(t, 44)) continue;
        if (memcmp((const void*)t, "APIC", 4) == 0) { madt = t; break; }
    }
    if (!madt || !ram_ok(madt, 44)) return false;
    uint32_t len = *(volatile uint32_t*)(madt + 4);
    if (len < 44 || len > 0x10000 || !ram_ok(madt, len)) return false;

    *lapic_base = *(volatile uint32_t*)(madt + 36);
    *ioapic_base = 0;
    int cnt = 0;
    int ison = 0;
    uint32_t off = 44;
    while (off + 2 <= len) {
        uint8_t type = *(volatile uint8_t*)(madt + off);
        uint8_t elen = *(volatile uint8_t*)(madt + off + 1);
        if (elen < 2 || off + elen > len) break;
        if (type == 0 && elen >= 8) {                 /* processor local APIC */
            uint8_t id = *(volatile uint8_t*)(madt + off + 3);
            uint32_t flags = *(volatile uint32_t*)(madt + off + 4);
            if ((flags & 1u) && cnt < max_ids) apic_ids[cnt++] = id;
        } else if (type == 1 && elen >= 12 && !*ioapic_base) {
            *ioapic_base = *(volatile uint32_t*)(madt + off + 4);
        } else if (type == 2 && elen >= 10 && iso && ison < max_iso) {
            /* IRQ source override: bus, source IRQ, GSI, flags */
            iso[ison].irq = *(volatile uint8_t*)(madt + off + 3);
            iso[ison].gsi = *(volatile uint32_t*)(madt + off + 4);
            iso[ison].flags = *(volatile uint16_t*)(madt + off + 8);
            ison++;
        }
        off += elen;
    }
    *id_count = cnt;
    if (iso_count) *iso_count = ison;
    return true;
}

void acpi_poweroff(void) {
    /* SLP_TYPa = 5, SLP_EN = bit13. */
    uint16_t val = (uint16_t)((5u << 10) | (1u << 13));
    uint16_t ports[2] = { pm1a_cnt, 0x604 };
    for (int i = 0; i < 2; i++) {
        uint32_t port = ports[i];
        if (!port) port = 0xB004;
        outw((uint16_t)port, val);
    }
    /* QEMU falls back to this port on newer machine types. */
    outw(0xB004, val);
    for (;;) __asm__ volatile ("cli; hlt");
}

void acpi_reboot(void) {
    while (inb(0x64) & 0x02) { }
    outb(0x64, 0xFE);
    for (;;) __asm__ volatile ("cli; hlt");
}
