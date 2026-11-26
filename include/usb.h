#ifndef MUOS_USB_H
#define MUOS_USB_H
#include "types.h"

/* UHCI (USB 1.1) host controller + HID boot keyboard. */
bool_t usb_init(void);
void   usb_tick(void);
bool_t usb_present(void);
int    usb_devices(void);
uint32_t usb_reports(void);
uint32_t usb_port_status(void);
const char* usb_vendor(void);

#endif
