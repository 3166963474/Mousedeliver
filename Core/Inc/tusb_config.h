#ifndef TUSB_CONFIG_H
#define TUSB_CONFIG_H

#define CFG_TUSB_MCU                  OPT_MCU_STM32F4
#define CFG_TUSB_OS                   OPT_OS_NONE
#define CFG_TUSB_RHPORT0_MODE         (OPT_MODE_HOST | OPT_MODE_FULL_SPEED)
#define CFG_TUSB_RHPORT1_MODE         (OPT_MODE_DEVICE | OPT_MODE_FULL_SPEED)

#define CFG_TUH_DEVICE_MAX            1
#define CFG_TUH_HUB                   0
#define CFG_TUH_HID                   4
#define CFG_TUH_INTERFACE_MAX         8
#define CFG_TUH_ENUMERATION_BUFSIZE   1024
#define CFG_TUH_HID_SET_PROTOCOL_ON_ENUM 0
#define CFG_TUH_DWC2_ENDPOINT_MAX     20
#define CFG_TUH_DWC2_IN_COMPLETE_CB   usb_tinyusb_host_in_complete

#define CFG_TUD_ENDPOINT0_SIZE        64
#define CFG_TUD_HID                   4
// Room for the 134-byte Feature Report declared by the wireless receiver.
#define CFG_TUD_HID_EP_BUFSIZE        160

// PB12 senses VBUS through GPIO. The bridge will explicitly attach the Device.
#define CFG_TUD_VBUS_DETECT_HW        0
#define CFG_TUD_DWC2_CONNECT_ON_INIT  0
#define CFG_TUD_DWC2_HID_RECONFIGURE  1
#define CFG_TUD_DWC2_IN_COMPLETE_CB   usb_tinyusb_device_in_complete

#endif
