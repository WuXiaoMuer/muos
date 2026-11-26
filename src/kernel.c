/* kernel.c - MuOS Main Kernel (v0.2)
 * x86 32-bit microkernel with GDT/IDT/PIC/PIT/MMU/Multitasking/Shell
 */

#include "types.h"
#include "vga.h"
#include "serial.h"
#include "gdt.h"
#include "idt.h"
#include "isr.h"
#include "pic.h"
#include "irq.h"
#include "pit.h"
#include "keyboard.h"
#include "mouse.h"
#include "mm.h"
#include "multiboot.h"
#include "kheap.h"
#include "tss.h"
#include "module.h"
#include "proc.h"
#include "pipe.h"
#include "ata.h"
#include "part.h"
#include "fat.h"
#include "ext2.h"
#include "swap.h"
#include "acpi.h"
#include "net.h"
#include "audio.h"
#include "apic.h"
#include "usb.h"
#include "fb.h"
#include "task.h"
#include "shell.h"
#include "test.h"
#include "string.h"
#include "logo.h"

/* Linker symbol - end of kernel image */
extern uint32_t _kernel_end;

/* Timer IRQ handler */
static void timer_handler(registers_t* regs) {
    pit_tick();
    /* Net is polled (RTL8139 has no IRQ here), so drive it from the tick:
     * this lets a process blocked in accept() receive its SYN/ACK. */
    net_tick();
    /* AC'97 bus master stops at LVI; keep the tone descriptor list armed. */
    audio_tick();
    /* USB HID interrupt endpoint: re-arm and drain reports. */
    usb_tick();
    /* Alarms and blocked-poll timeouts for every process. */
    proc_tick_all();
    /* Round-robin preemption between Ring3 processes (no-op in kernel). */
    proc_sched_tick(regs);
}


/* Main kernel entry */
void kernel_main(uint32_t magic, uint32_t mb_info_addr) {
    serial_init();
    vga_init();
    vga_clear();

    /* Boot banner - VGA */
    vga_setcolor(vga_entry_color(VGA_LIGHT_CYAN, VGA_BLACK));
    vga_print("============================================\n");
    vga_print("             MuOS Kernel v1.2\n");
    vga_print("         x86 32-bit Microkernel\n");
    vga_print("============================================\n\n");
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY, VGA_BLACK));

    /* 1. GDT */
    gdt_init();
    vga_print("[OK] GDT initialized\n");
    serial_write("[OK] GDT initialized\n");

    /* 2. IDT */
    idt_init();
    vga_print("[OK] IDT initialized (256 entries)\n");
    serial_write("[OK] IDT initialized\n");

    /* 3. PIC */
    pic_init();
    pic_disable(); /* Mask all IRQs initially */
    vga_print("[OK] PIC remapped (master: 0x20, slave: 0x28)\n");
    serial_write("[OK] PIC remapped\n");

    /* 4. Memory management */
    const multiboot_info_t* mb = NULL;
    if (magic == MULTIBOOT_MAGIC && mb_info_addr != 0) {
        mb = (const multiboot_info_t*)mb_info_addr;
    }

    /* Parse modules before mm_init: the module table/data live in ordinary
     * RAM that the page tables and kernel heap would otherwise overwrite. */
    modules_init(mb);

    /* Kernel_end must be a *physical* address for the bitmap allocator
     * (the image is linked higher-half, so subtract the base bias). */
    uint32_t kernel_end = (((uint32_t)&_kernel_end - KERNEL_VBASE) +
                           PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    mm_init(mb, kernel_end);
    vga_print("[OK] Physical memory: "); vga_print_dec(mm_get_total_pages() * 4);
    vga_print(" KB total, "); vga_print_dec(mm_get_free_pages() * 4);
    vga_print(" KB free\n");
    if (mm_get_mmap_regions() > 0) {
        vga_print("[OK] Memory map: "); vga_print_dec(mm_get_mmap_regions());
        vga_print(" usable region(s)\n");
    } else {
        vga_print("[WARN] No multiboot memory map, using mem_upper fallback\n");
    }
    serial_write("[OK] Physical memory manager initialized\n");
    {   /* serial copy of the RAM totals so headless tests can assert them */
        char b[12];
        serial_write("[mem] total=");
        u32_to_dec(b, mm_get_total_pages() * 4); serial_write(b);
        serial_write(" KB free=");
        u32_to_dec(b, mm_get_free_pages() * 4); serial_write(b);
        serial_write(" KB\n");
    }

    /* 5. Enable paging */
    mm_enable_paging();
    vga_print("[OK] Paging enabled (identity map)\n");
    serial_write("[OK] Paging enabled\n");

    /* 5a. VBE linear framebuffer (only the ISO bootloader sets it up;
     * fb_pending() checks the 'VBE1' descriptor, independent of mb). */
    if (fb_pending() && fb_enable()) {
        vga_repaint();
        vga_print("[OK] VBE framebuffer ");
        vga_print_dec(fb_width()); vga_print("x"); vga_print_dec(fb_height());
        vga_print("x"); vga_print_dec(fb_bpp()); vga_print("\n");
        serial_write("[OK] VBE framebuffer enabled\n");
    } else if (mb == NULL) {
        vga_print("[WARN] No VBE framebuffer (text mode)\n");
        serial_write("[WARN] No VBE framebuffer\n");
    }

    /* 5b. Kernel heap (needs paging: heap pages live anywhere in RAM) */
    kheap_init();
    if (kheap_ready()) {
        vga_print("[OK] Kernel heap (1MB)\n");
        serial_write("[OK] Kernel heap initialized\n");
    } else {
        vga_print("[WARN] Kernel heap unavailable\n");
        serial_write("[WARN] Kernel heap unavailable\n");
    }

    /* 5b2. Multiboot modules (parsed before mm_init, reserved by mm) */
    if (modules_count() > 0) {
        vga_print("[OK] Modules: ");
        vga_print_dec(modules_count());
        vga_putchar('\n');
        serial_write("[OK] Multiboot modules loaded\n");
    }

    /* 5c. TSS + Ring0 entry stack for Ring3 (int 0x80 / IRQs from user) */
    if (tss_init()) {
        vga_print("[OK] TSS (Ring3 entry stack 8KB)\n");
        serial_write("[OK] TSS initialized\n");
    } else {
        vga_print("[WARN] TSS unavailable, user mode disabled\n");
        serial_write("[WARN] TSS unavailable\n");
    }

    /* 6. PIT timer */
    pit_init(100); /* 100 Hz */
    irq_register_handler(0, timer_handler);
    vga_print("[OK] PIT initialized at 100 Hz\n");
    serial_write("[OK] PIT initialized at 100 Hz\n");

    /* 6b. ATA disk (primary master, PIO / 28-bit LBA) */
    if (ata_init()) {
        vga_print("[OK] ATA disk: ");
        vga_print(ata_model());
        vga_print(" (");
        vga_print_dec(ata_sector_count() / 2);
        vga_print(" KB)\n");
        serial_write("[OK] ATA disk present\n");

        /* Partition table, then read-only FAT32 / ext2 volumes. */
        part_init();
        if (fat_init()) {
            vga_print("[OK] FAT32: ");
            vga_print(fat_label());
            vga_print("\n");
            serial_write("[OK] FAT32 mounted\n");
        }
        if (ext2_init()) {
            vga_print("[OK] ext2: ");
            vga_print(ext2_volume());
            vga_print("\n");
            serial_write("[OK] ext2 mounted\n");
        }

        /* Page swap: only claim the disk tail when no partition table and
         * no FAT32/ext2 volume occupies it (i.e. this is the MuFS disk). */
        if (!part_is_partitioned() && !fat_present() && !ext2_present())
            swap_init();
    } else {
        vga_print("[WARN] No ATA disk on the primary bus\n");
        serial_write("[WARN] No ATA disk\n");
    }

    /* 6b2. ACPI FADT (PM1a control; independent of the disk) */
    acpi_init();

    /* 6c. SMP: local APIC, I/O APIC and application processors */
    if (smp_init()) {
        vga_print("[OK] SMP: application processors online\n");
    } else {
        vga_print("[--] SMP: single CPU\n");
        serial_write("[smp] single CPU\n");
    }

    /* 6d. Network card (RTL8139, or Intel E1000) + minimal IPv4 stack */
    if (net_init()) {
        vga_print("[OK] Network: ");
        vga_print(net_driver_name());
        vga_print(", 10.0.2.15/24\n");
        serial_write("[OK] network initialized\n");
    } else {
        vga_print("[WARN] No supported network card (RTL8139/E1000)\n");
        serial_write("[WARN] no supported network card\n");
    }

    /* 6e. AC'97 audio (QEMU -device AC97) */
    if (audio_init()) {
        vga_print("[OK] Audio: AC'97 48kHz stereo\n");
    } else {
        serial_write("[audio] no AC'97 codec\n");
    }

    /* 7. Keyboard */
    keyboard_init();
    vga_print("[OK] Keyboard\n");

    /* 8. Mouse (PS/2 aux port; IRQ12 routed through keyboard.c) */
    if (mouse_init()) {
        vga_print("[OK] PS/2 mouse\n");
        serial_write("[OK] PS/2 mouse\n");
    } else {
        vga_print("[WARN] PS/2 mouse unavailable\n");
    }

    /* 8c. USB: UHCI controller + HID boot keyboard */
    if (usb_init()) {
        vga_print("[OK] USB: ");
        vga_print(usb_vendor());
        vga_print("\n");
    }

    /* 9. Multitasking */
    task_init();
    vga_print("[OK] Scheduler\n");
    serial_write("[OK] Scheduler started\n");

    /* 9c. Built-in self-test suite (runs before entering shell).
     * Register the kernel as a task first so the task tests pass. */
    task_register("kernel");
    proc_init();
    pipe_init();
    tests_run();

    /* Boot animation */
    vga_setcolor(vga_entry_color(VGA_LIGHT_CYAN, VGA_BLACK));
    vga_print("\n  Starting MuOS " MUOS_VERSION);
    for (int i = 0; i < 6; i++) {
        for (volatile int d = 0; d < 2000000; d++) __asm__ volatile("nop");
        vga_putchar('.');
    }
    vga_print("\n\n");
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY, VGA_BLACK));

    /* 10. Enter shell directly on the kernel stack. The original
     * task-stack handoff (built a fake interrupt frame in a freshly
     * allocated stack) was unreliable — the physical frames handed out
     * above 4MB were not mapped by the page tables, so touching the
     * stack page faulted. For a single-task system, calling shell_run()
     * from the kernel stack works fine; real multitasking returns with
     * the user-mode milestone (see ROADMAP.md). */

    /* Rename the registered task to "shell" so the running entity
     * still appears with the right name in `tasks` / `ps`. */
    if (task_get_current()) {
        task_t* t = task_get_current();
        strncpy(t->name, "shell", TASK_NAME_MAX - 1);
        t->name[TASK_NAME_MAX - 1] = '\0';
    }

    /* The shell runs as a normal C call from the boot task entry
     * (kernel stack), not as a context-switched task. The scheduler
     * and task structs are kept around for `tasks` / `ps` / `task_*`
     * introspection but no actual switching happens. */
    __asm__ volatile ("cld; sti");
    shell_run();
    for (;;) { __asm__ volatile ("hlt"); }
}
