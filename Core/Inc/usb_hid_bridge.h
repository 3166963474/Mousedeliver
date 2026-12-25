#ifndef USB_HID_BRIDGE_H
#define USB_HID_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>

void usb_hid_bridge_host_mount(uint8_t address);
void usb_hid_bridge_host_unmount(uint8_t address);
void usb_hid_bridge_task(void);
bool usb_hid_bridge_take_reconnect(void);
void usb_hid_bridge_latency_init(uint32_t clock_hz);
void usb_hid_bridge_rx_stamp(uint8_t epnum, uint32_t cycles);
void usb_hid_bridge_tx_stamp(uint8_t epnum, uint32_t cycles, uint32_t completed_ms);

#endif
