#pragma once

#include <stddef.h>
#include <stdint.h>

/* USB descriptor reader for the single boot-HID profile. */
enum {
    ONES_USB_OK = 0,
    ONES_USB_ERR_ARGUMENT = -1,
    ONES_USB_ERR_FORMAT = -2,
    ONES_USB_ERR_UNSUPPORTED = -3,
    ONES_USB_ERR_NOT_FOUND = -4,
};

typedef struct ones_usb_device_desc {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t bcdUSB;
    uint8_t bDeviceClass;
    uint8_t bDeviceSubClass;
    uint8_t bDeviceProtocol;
    uint8_t bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t bNumConfigurations;
} ones_usb_device_desc_t;

typedef struct ones_usb_hid_info {
    uint8_t configuration_value;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t interface_protocol;
    uint8_t endpoint_address;
    uint16_t max_packet;
    uint8_t interval_usb;
    uint16_t report_descriptor_length;
} ones_usb_hid_info_t;

typedef struct ones_usb_boot_keyboard {
    uint8_t modifiers;
    uint8_t keys[6];
} ones_usb_boot_keyboard_t;

typedef struct ones_usb_boot_mouse {
    uint8_t buttons;
    int8_t x;
    int8_t y;
    int8_t wheel;
} ones_usb_boot_mouse_t;

int ones_usb_parse_boot_keyboard(const uint8_t *data, size_t length,
        ones_usb_boot_keyboard_t *out);
int ones_usb_parse_boot_mouse(const uint8_t *data, size_t length,
        ones_usb_boot_mouse_t *out);

/*
 * 只接受 18-byte Device Descriptor，且 bMaxPacketSize0 必须是 8/16/32/64。
 * 解析结果来自调用者提供的 CPU 可读字节，不触碰 DMA 映射。
 */
int ones_usb_parse_device_descriptor(const uint8_t *data, size_t length,
        ones_usb_device_desc_t *out);

/*
 * 在完整 Configuration Descriptor blob 中查找唯一的 HID interface 和 EP1
 * interrupt IN endpoint。wTotalLength 之外的字节不被读取；截断、零长度、
 * 多于一个 HID interface、非 0x81 的 interrupt IN 或 packet >64 均 fail closed。
 */
int ones_usb_find_hid_interface(const uint8_t *data, size_t length,
        ones_usb_hid_info_t *out);
