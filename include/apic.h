#ifndef MUOS_APIC_H
#define MUOS_APIC_H
#include "types.h"

#define AP_MAX 8

/* Bring up the local APIC and start the application processors listed in the
 * ACPI MADT via INIT-SIPI-SIPI. APs park in a spin loop; the BSP keeps using
 * the PIC for its own interrupts. Returns true when at least one AP came
 * online. */
bool_t   smp_init(void);
bool_t   smp_present(void);
int      smp_cpus(void);            /* BSP + online APs */
uint32_t smp_bsp_id(void);
uint32_t smp_lapic_base(void);
uint32_t smp_ioapic_base(void);
uint32_t smp_ap_online(void);
uint32_t smp_ap_spin(int index);    /* per-AP heartbeat counter */
uint32_t smp_ap_ticks(int index);   /* per-AP LAPIC timer interrupts */
int      smp_ap_ids(uint8_t* out, int max);

/* Called from the vector-0x40 stub on an AP (local APIC timer). */
void     ap_timer_irq(void);

/* I/O APIC routing: when true, ISA IRQs 0-15 are delivered through the I/O
 * APIC to the BSP LAPIC with vectors 0x20+n; interrupt handlers must send an
 * LAPIC EOI (the 8259 is masked). */
bool_t   ioapic_routed(void);
void     lapic_eoi(void);

#endif
