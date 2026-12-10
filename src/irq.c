#include "irq.h"
#include "pic.h"
#include "apic.h"
#include "io.h"

static irq_handler_t irq_handlers[16];

void irq_register_handler(uint8_t irq, irq_handler_t handler) {
    if (irq < 16) {
        irq_handlers[irq] = handler;
        pic_unmask(irq);
    }
}

/* Called from assembly irq_common stub */
void irq_handler(registers_t* regs) {
    /* Per-AP local APIC timer (vector 0x40) shares the stub but is not a
     * PIC/IOAPIC line: bump the per-CPU counter and ack the LAPIC. */
    if (regs->int_no == 0x40) {
        ap_timer_irq();
        lapic_eoi();
        return;
    }

    uint8_t irq = regs->int_no - 0x20;
    if (irq >= 16) return;  /* not a PIC vector; never trust blindly */

    if (ioapic_routed()) {
        /* I/O APIC delivery: no 8259 spurious-ISR games; just ack the LAPIC
         * (and the masked PIC for the transition). */
        if (irq_handlers[irq] != NULL) irq_handlers[irq](regs);
        lapic_eoi();
        return;
    }

    /* Handle spurious IRQ7/IRQ15 */
    if (irq == 7) {
        uint8_t isr = inb(0x20) & 0x80; /* Check master PIC ISR bit 7 */
        if (!isr) {
            return; /* Spurious - don't send EOI to master */
        }
    }
    if (irq == 15) {
        uint8_t isr = inb(0xA0) & 0x80; /* Check slave PIC ISR bit 7 */
        if (!isr) {
            pic_send_eoi(7); /* Send EOI to master only */
            return;
        }
    }

    if (irq_handlers[irq] != NULL) {
        irq_handlers[irq](regs);
    }

    pic_send_eoi(irq);
}
