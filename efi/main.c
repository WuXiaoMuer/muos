/* main.c - MuOS UEFI (IA32) loader.
 *
 * Runs as BOOTIA32.EFI, gathers the EFI memory map, GOP framebuffer and RSDP,
 * exits boot services, converts the memory map to Multiboot format and jumps
 * to the MuOS kernel image at 0x100000 with EAX=0x2BADB002/EBX=mb_info, i.e.
 * exactly what a Multiboot loader would hand over to boot.s.
 *
 * The kernel flat image is embedded in this application, so no file system
 * protocol is needed. Logs go straight to COM1.
 */
#include "efi.h"

#define KERNEL_LOAD   0x100000u
#define MB_INFO_ADDR  0x70000u
#define MB_MMAP_ADDR  0x72000u
#define MB_MAGIC      0x2BADB002u
#define VBE_ADDR      0x6F00u
#define RSDP_HINT     0x6F20u

extern u8 binary_kernel_flat_bin_start[];
extern u8 binary_kernel_flat_bin_end[];

static efi_system_table_t* ST;
static efi_boot_services_t* BS;

/* ---------------- serial console (COM1) ---------------- */

static u8 inb_(u16 p) {
    u8 v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static void outb_(u16 p, u8 v) {
    __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(p));
}
static void serial_init(void) {
    outb_(0x3FB, 0x80);   /* DLAB */
    outb_(0x3F8, 0x01);   /* divisor 1 = 115200 */
    outb_(0x3F9, 0x00);
    outb_(0x3FB, 0x03);   /* 8N1 */
    outb_(0x3FA, 0xC7);   /* FIFO */
    outb_(0x3FC, 0x03);
}
static void puts_(const char* s) {
    for (; *s; s++) {
        if (*s == '\n') {
            while (!(inb_(0x3FD) & 0x20)) { }
            outb_(0x3F8, '\r');
        }
        while (!(inb_(0x3FD) & 0x20)) { }
        outb_(0x3F8, (u8)*s);
    }
}
static void puthex(u32 v) {
    char b[11];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 8; i++) {
        u32 d = (v >> (28 - i * 4)) & 0xF;
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    b[10] = 0;
    puts_(b);
}
static void putdec(u32 v) {
    char b[12];
    int i = 11;
    b[i] = 0;
    if (!v) b[--i] = '0';
    while (v && i > 0) { b[--i] = (char)('0' + v % 10); v /= 10; }
    puts_(b + i);
}

/* ---------------- helpers ---------------- */

static int guid_eq(const efi_guid_t* a, const efi_guid_t* b) {
    const u8* x = (const u8*)a;
    const u8* y = (const u8*)b;
    for (int i = 0; i < 16; i++) if (x[i] != y[i]) return 0;
    return 1;
}

static void* memcpy_(void* dst, const void* src, u32 n) {
    u8* d = (u8*)dst;
    const u8* s = (const u8*)src;
    while (n--) *d++ = *s++;
    return dst;
}
static void memclr_(void* dst, u32 n) {
    u8* d = (u8*)dst;
    while (n--) *d++ = 0;
}

static u32 map_type(u32 efi_type) {
    switch (efi_type) {
    case 1: case 2: case 3: case 4: case 7:   /* loader/boot/conventional */
        return 1;
    case 9:  return 3;                        /* ACPI reclaimable */
    case 10: return 4;                        /* ACPI NVS */
    default: return 2;                        /* reserved */
    }
}

static efi_guid_t GUID_GOP = {
    0x9042A9DEu, 0x23DCu, 0x4A38u,
    {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}
};
static efi_guid_t GUID_ACPI2 = {
    0x8868E871u, 0xE4F1u, 0x11D3u,
    {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}
};
static efi_guid_t GUID_ACPI1 = {
    0xEB9D2D30u, 0x2D88u, 0x11D3u,
    {0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D}
};

/* ---------------- entry ---------------- */

u32 efi_main(efi_handle_t image, efi_system_table_t* st) {
    ST = st;
    BS = st->BootServices;
    serial_init();
    puts_("[uefi] MuOS EFI loader (IA32)\n");

    if (BS->SetWatchdogTimer) BS->SetWatchdogTimer(0, 0, 0, 0);

    /* Framebuffer via GOP. */
    u64 fb_base = 0;
    u32 fb_w = 0, fb_h = 0, fb_pitch = 0;
    efi_gop_t* gop = 0;
    if (!EFI_ERROR(BS->LocateProtocol(&GUID_GOP, 0, (void**)&gop)) && gop) {
        gop->SetMode(gop, 0);
        efi_gop_mode_t* m = gop->Mode;
        if (m && m->Info) {
            fb_base  = m->FrameBufferBase;
            fb_w     = m->Info->HorizontalResolution;
            fb_h     = m->Info->VerticalResolution;
            fb_pitch = m->Info->PixelsPerScanLine * 4u;
            puts_("[uefi] GOP framebuffer ");
            puthex((u32)fb_base); puts_(" ");
            putdec(fb_w); puts_("x"); putdec(fb_h);
            puts_(" pitch "); putdec(fb_pitch); puts_("\n");
        }
    } else {
        puts_("[uefi] no GOP, kernel will use VGA text\n");
    }

    /* ACPI RSDP from the configuration table. */
    u64 rsdp = 0;
    if (ST->ConfigurationTable) {
        for (u32 i = 0; i < ST->NumberOfTableEntries; i++) {
            efi_config_table_t* e = &ST->ConfigurationTable[i];
            if (guid_eq(&e->VendorGuid, &GUID_ACPI2) ||
                guid_eq(&e->VendorGuid, &GUID_ACPI1)) {
                rsdp = (u64)(u32)e->VendorTable;
                break;
            }
        }
    }
    puts_("[uefi] RSDP "); puthex((u32)rsdp); puts_("\n");

    /* Memory map: allocate a pool buffer, growing until GetMemoryMap fits. */
    u8* map = 0;
    u32 map_size = 0, map_key = 0, desc_size = 0, desc_ver = 0;
    u32 want = 0x4000;
    for (int attempt = 0; attempt < 10; attempt++) {
        void* buf = 0;
        if (EFI_ERROR(BS->AllocatePool(2 /* EfiLoaderData */, want, &buf)))
            return 1;
        u32 sz = want;
        efi_status_t rc = BS->GetMemoryMap(&sz, buf, &map_key,
                                           &desc_size, &desc_ver);
        if (!EFI_ERROR(rc)) { map = (u8*)buf; map_size = sz; break; }
        BS->FreePool(buf);
        want = sz + 0x2000;
    }
    if (!map) { puts_("[uefi] GetMemoryMap failed\n"); return 2; }
    puts_("[uefi] memory map "); putdec(map_size);
    puts_(" bytes, desc "); putdec(desc_size); puts_("\n");

    /* Exit boot services; retry once with a fresh map/key if needed. */
    efi_status_t rc = BS->ExitBootServices(image, map_key);
    if (EFI_ERROR(rc)) {
        u32 sz = map_size;
        BS->GetMemoryMap(&sz, map, &map_key, &desc_size, &desc_ver);
        rc = BS->ExitBootServices(image, map_key);
        if (EFI_ERROR(rc)) { puts_("[uefi] ExitBootServices failed\n"); return 3; }
    }
    puts_("[uefi] boot services exited\n");

    /* Convert the EFI map to Multiboot format at MB_MMAP_ADDR. */
    u32 mmap_len = 0;
    u64 upper_bytes = 0;
    u32 count = map_size / desc_size;
    for (u32 i = 0; i < count; i++) {
        efi_mem_desc_t* d = (efi_mem_desc_t*)(map + i * desc_size);
        u64 bytes = d->NumberOfPages * 4096ULL;
        if (!bytes) continue;
        u32 type = map_type(d->Type);
        u8* p = (u8*)(MB_MMAP_ADDR + mmap_len);
        *(u32*)p = 20;
        *(u64*)(p + 4) = d->PhysicalStart;
        *(u64*)(p + 12) = bytes;
        *(u32*)(p + 20) = type;
        mmap_len += 24;
        if (mmap_len >= 0x2000) break;      /* keep within the reserved page */
        if (type == 1 && d->PhysicalStart + bytes > 0x100000ULL) {
            u64 start = d->PhysicalStart < 0x100000ULL ? 0x100000ULL
                                                       : d->PhysicalStart;
            upper_bytes += (d->PhysicalStart + bytes) - start;
        }
    }

    u32* mi = (u32*)MB_INFO_ADDR;
    memclr_(mi, 96);
    mi[0] = 0x1u | 0x40u;                   /* MEM | MMAP */
    mi[1] = 639;                            /* mem_lower KB */
    u64 upper_kb = upper_bytes / 1024ULL;
    if (upper_kb > 0xFFFFFFFFULL) upper_kb = 0xFFFFFFFFULL;
    mi[2] = (u32)upper_kb;
    mi[11] = mmap_len;                      /* mmap_length */
    mi[12] = MB_MMAP_ADDR;                  /* mmap_addr */

    /* Framebuffer descriptor consumed by fb.c (same layout as boot_cd.s). */
    if (fb_base && fb_w && fb_h) {
        u32* vbe = (u32*)VBE_ADDR;
        vbe[0] = 0x31454256u;               /* 'VBE1' */
        vbe[1] = (u32)fb_base;
        vbe[2] = fb_w;
        vbe[3] = fb_h;
        vbe[4] = 32;
        vbe[5] = fb_pitch;
        vbe[6] = 0;
    }
    *(u32*)RSDP_HINT = (u32)rsdp;

    /* Copy the embedded kernel flat image to 1MB and hand over. */
    u32 ksize = (u32)(binary_kernel_flat_bin_end -
                      binary_kernel_flat_bin_start);
    puts_("[uefi] kernel "); putdec(ksize); puts_(" bytes -> 0x100000\n");
    memcpy_((void*)KERNEL_LOAD, binary_kernel_flat_bin_start, ksize);
    puts_("[uefi] jumping to kernel\n");

    __asm__ volatile (
        "cli\n"
        "movl $0x2BADB002, %%eax\n"
        "movl %0, %%ebx\n"
        "movl %%cr0, %%ecx\n"
        "andl $0x7FFFFFFF, %%ecx\n"
        "movl %%ecx, %%cr0\n"
        "jmp *%1\n"
        :
        : "r"(MB_INFO_ADDR), "r"(KERNEL_LOAD)
        : "eax", "ebx", "ecx", "memory");
    return 0;
}
