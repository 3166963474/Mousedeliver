#ifndef USB_TINYUSB_H
#define USB_TINYUSB_H

#include <stdbool.h>

bool usb_tinyusb_init(void);
void usb_tinyusb_task(bool upstream_vbus);
void usb_log(const char *format, ...);

#endif
