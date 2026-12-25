#ifndef USB_DESCRIPTOR_CACHE_H
#define USB_DESCRIPTOR_CACHE_H

#include <stdbool.h>
#include <stdint.h>

void usb_descriptor_cache_mount(uint8_t address);
void usb_descriptor_cache_unmount(uint8_t address);
void usb_descriptor_cache_task(void);
bool usb_descriptor_cache_ready(void);
typedef struct {
  uint8_t number;
  uint8_t ep_in;
  uint8_t ep_out;
} usb_hid_interface_t;

const usb_hid_interface_t *usb_descriptor_cache_hid_interface(uint8_t instance);
const uint8_t *usb_descriptor_cache_configuration(uint8_t value);
const uint8_t *usb_descriptor_cache_alternate(uint8_t interface_number, uint8_t alternate);
void usb_descriptor_cache_activate_configuration(uint8_t value);
void usb_descriptor_cache_activate_alternate(uint8_t interface_number, uint8_t alternate);

#endif
