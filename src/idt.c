#include "idt.h"
#include "isr.h"
#include "irq.h"
#include "syscall.h"

static struct idt_entry idt[256];
static struct idt_ptr   idt_ptr;

void idt_set_gate(uint8_t num, uint32_t base, uint16_t sel, uint8_t flags) {
    idt[num].base_low  = base & 0xFFFF;
    idt[num].base_high = (base >> 16) & 0xFFFF;
    idt[num].selector  = sel;
    idt[num].zero      = 0;
    idt[num].flags     = flags /* 0x8E = Present, Ring0, 32-bit interrupt gate */;
}

void idt_init(void) {
    idt_ptr.limit = sizeof(idt) - 1;
    idt_ptr.base  = (uint32_t)&idt;

    /* Exceptions 0-31, then override with real handlers below */
    /* Exception ISRs (0-31) */
    idt_set_gate(0,  (uint32_t)isr0,  0x08, 0x8E);
    idt_set_gate(1,  (uint32_t)isr1,  0x08, 0x8E);
    idt_set_gate(2,  (uint32_t)isr2,  0x08, 0x8E);
    idt_set_gate(3,  (uint32_t)isr3,  0x08, 0x8E);
    idt_set_gate(4,  (uint32_t)isr4,  0x08, 0x8E);
    idt_set_gate(5,  (uint32_t)isr5,  0x08, 0x8E);
    idt_set_gate(6,  (uint32_t)isr6,  0x08, 0x8E);
    idt_set_gate(7,  (uint32_t)isr7,  0x08, 0x8E);
    idt_set_gate(8,  (uint32_t)isr8,  0x08, 0x8E);
    idt_set_gate(9,  (uint32_t)isr9,  0x08, 0x8E);
    idt_set_gate(10, (uint32_t)isr10, 0x08, 0x8E);
    idt_set_gate(11, (uint32_t)isr11, 0x08, 0x8E);
    idt_set_gate(12, (uint32_t)isr12, 0x08, 0x8E);
    idt_set_gate(13, (uint32_t)isr13, 0x08, 0x8E);
    idt_set_gate(14, (uint32_t)isr14, 0x08, 0x8E);
    idt_set_gate(15, (uint32_t)isr15, 0x08, 0x8E);
    idt_set_gate(16, (uint32_t)isr16, 0x08, 0x8E);
    idt_set_gate(17, (uint32_t)isr17, 0x08, 0x8E);
    idt_set_gate(18, (uint32_t)isr18, 0x08, 0x8E);
    idt_set_gate(19, (uint32_t)isr19, 0x08, 0x8E);
    idt_set_gate(20, (uint32_t)isr20, 0x08, 0x8E);
    idt_set_gate(21, (uint32_t)isr21, 0x08, 0x8E);
    idt_set_gate(22, (uint32_t)isr22, 0x08, 0x8E);
    idt_set_gate(23, (uint32_t)isr23, 0x08, 0x8E);
    idt_set_gate(24, (uint32_t)isr24, 0x08, 0x8E);
    idt_set_gate(25, (uint32_t)isr25, 0x08, 0x8E);
    idt_set_gate(26, (uint32_t)isr26, 0x08, 0x8E);
    idt_set_gate(27, (uint32_t)isr27, 0x08, 0x8E);
    idt_set_gate(28, (uint32_t)isr28, 0x08, 0x8E);
    idt_set_gate(29, (uint32_t)isr29, 0x08, 0x8E);
    idt_set_gate(30, (uint32_t)isr30, 0x08, 0x8E);
    idt_set_gate(31, (uint32_t)isr31, 0x08, 0x8E);

    /* IRQ handlers (0x20-0x2F, remapped by PIC) */
    idt_set_gate(0x20, (uint32_t)irq0,  0x08, 0x8E);
    idt_set_gate(0x21, (uint32_t)irq1,  0x08, 0x8E);
    idt_set_gate(0x22, (uint32_t)irq2,  0x08, 0x8E);
    idt_set_gate(0x23, (uint32_t)irq3,  0x08, 0x8E);
    idt_set_gate(0x24, (uint32_t)irq4,  0x08, 0x8E);
    idt_set_gate(0x25, (uint32_t)irq5,  0x08, 0x8E);
    idt_set_gate(0x26, (uint32_t)irq6,  0x08, 0x8E);
    idt_set_gate(0x27, (uint32_t)irq7,  0x08, 0x8E);
    idt_set_gate(0x28, (uint32_t)irq8,  0x08, 0x8E);
    idt_set_gate(0x29, (uint32_t)irq9,  0x08, 0x8E);
    idt_set_gate(0x2A, (uint32_t)irq10, 0x08, 0x8E);
    idt_set_gate(0x2B, (uint32_t)irq11, 0x08, 0x8E);
    idt_set_gate(0x2C, (uint32_t)irq12, 0x08, 0x8E);
    idt_set_gate(0x2D, (uint32_t)irq13, 0x08, 0x8E);
    idt_set_gate(0x2E, (uint32_t)irq14, 0x08, 0x8E);
    idt_set_gate(0x2F, (uint32_t)irq15, 0x08, 0x8E);

    /* Vectors 0x30-0xFF: present no-op gates so unexpected/spurious
     * interrupts iret instead of raising #NF cascades. */
    for (uint16_t v = 0x30; v < 256; v++)
        idt_set_gate((uint8_t)v, (uint32_t)isr_ignore, 0x08, 0x8E);

    /* int 0x80: Ring3-callable syscall gate (0xEE = present, DPL3,
     * 32-bit interrupt gate). Set after the loop so it is not clobbered. */
    idt_set_gate(0x80, (uint32_t)syscall_entry, 0x08, 0xEE);

    /* 0x40: per-AP local APIC timer (periodic, only used by APs). */
    idt_set_gate(0x40, (uint32_t)ap_timer_entry, 0x08, 0x8E);

    idt_load_current();
}

void idt_load_current(void) {
    __asm__ volatile ("lidt %0" : : "m"(idt_ptr));
}
