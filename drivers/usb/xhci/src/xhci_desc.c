#include "xhci_desc.h"

#include <string.h>

#define USB_DESC_DEVICE 0x01u
#define USB_DESC_CONFIG 0x02u
#define USB_DESC_INTERFACE 0x04u
#define USB_DESC_ENDPOINT 0x05u
#define USB_DESC_HID 0x21u
#define USB_DESC_REPORT 0x22u

static uint16_t usb_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

int ones_usb_parse_device_descriptor(const uint8_t *data, size_t length,
        ones_usb_device_desc_t *out)
{
    if (!data || !out)
        return ONES_USB_ERR_ARGUMENT;
    if (length < 18u)
        return ONES_USB_ERR_FORMAT;
    if (data[0] != 18u || data[1] != USB_DESC_DEVICE)
        return ONES_USB_ERR_FORMAT;
    uint8_t mps0 = data[7];
    if (mps0 != 8u && mps0 != 16u && mps0 != 32u && mps0 != 64u)
        return ONES_USB_ERR_UNSUPPORTED;
    if (data[17] == 0)
        return ONES_USB_ERR_UNSUPPORTED;
    memset(out, 0, sizeof(*out));
    out->bLength = data[0];
    out->bDescriptorType = data[1];
    out->bcdUSB = usb_le16(&data[2]);
    out->bDeviceClass = data[4];
    out->bDeviceSubClass = data[5];
    out->bDeviceProtocol = data[6];
    out->bMaxPacketSize0 = mps0;
    out->idVendor = usb_le16(&data[8]);
    out->idProduct = usb_le16(&data[10]);
    out->bcdDevice = usb_le16(&data[12]);
    out->bNumConfigurations = data[17];
    return ONES_USB_OK;
}

int ones_usb_find_hid_interface(const uint8_t *data, size_t length,
        ones_usb_hid_info_t *out)
{
    if (!data || !out)
        return ONES_USB_ERR_ARGUMENT;
    if (length < 9u)
        return ONES_USB_ERR_FORMAT;
    if (data[0] != 9u || data[1] != USB_DESC_CONFIG)
        return ONES_USB_ERR_FORMAT;
    uint16_t total = usb_le16(&data[2]);
    if (total < 9u || total > length)
        return ONES_USB_ERR_FORMAT;
    if (data[5] == 0)
        return ONES_USB_ERR_UNSUPPORTED;
    if (data[4] == 0)
        return ONES_USB_ERR_UNSUPPORTED;

    ones_usb_hid_info_t found;
    ones_usb_hid_info_t result;
    memset(&found, 0, sizeof(found));
    memset(&result, 0, sizeof(result));
    int selected = 0;
    int active = 0;
    int endpoint_found = 0;
    int report_found = 0;
    uint8_t config_value = data[5];
    size_t offset = 0;
    while (offset < total) {
        if (offset + 2u > total)
            return ONES_USB_ERR_FORMAT;
        uint8_t length_desc = data[offset];
        uint8_t type = data[offset + 1u];
        if (length_desc < 2u || offset + length_desc > total)
            return ONES_USB_ERR_FORMAT;
        const uint8_t *desc = &data[offset];
        if (type == USB_DESC_INTERFACE) {
            if (length_desc < 9u)
                return ONES_USB_ERR_FORMAT;
            /*
             * 只挑 boot-HID 接口（class 3/subclass 1/protocol 1|2）。
             * 复合键盘的 consumer control 等其他 HID 接口直接跳过。
             */
            if (active && !selected && endpoint_found && report_found
                    && found.report_descriptor_length != 0) {
                result = found;
                selected = 1;
            }
            active = !selected && desc[5] == 3u && desc[6] == 1u
                && (desc[7] == 1u || desc[7] == 2u)
                && desc[3] == 0u;
            if (active) {
                found = (ones_usb_hid_info_t){0};
                found.configuration_value = config_value;
                found.interface_number = desc[2];
                found.alternate_setting = desc[3];
                found.interface_protocol = desc[7];
                endpoint_found = 0;
                report_found = 0;
            }
        } else if (active && type == USB_DESC_HID) {
            if (length_desc < 9u)
                return ONES_USB_ERR_FORMAT;
            if (desc[5] == 0)
                return ONES_USB_ERR_UNSUPPORTED;
            if (desc[6] == USB_DESC_REPORT) {
                found.report_descriptor_length = usb_le16(&desc[7]);
                report_found = 1;
            }
        } else if (active && type == USB_DESC_ENDPOINT) {
            if (length_desc < 7u)
                return ONES_USB_ERR_FORMAT;
            uint8_t attributes = desc[3] & 0x03u;
            uint8_t address = desc[2];
            if (attributes == 3u && (address & 0x80u) != 0) {
                if (address != 0x81u)
                    return ONES_USB_ERR_UNSUPPORTED;
                if (endpoint_found)
                    return ONES_USB_ERR_UNSUPPORTED;
                uint16_t max_packet = usb_le16(&desc[4]) & 0x07ffu;
                if (max_packet == 0 || max_packet > 64u)
                    return ONES_USB_ERR_UNSUPPORTED;
                if (desc[6] == 0)
                    return ONES_USB_ERR_UNSUPPORTED;
                found.endpoint_address = address;
                found.max_packet = max_packet;
                found.interval_usb = desc[6];
                endpoint_found = 1;
            }
        }
        offset += length_desc;
    }
    if (offset != total)
        return ONES_USB_ERR_FORMAT;
    if (active && !selected && endpoint_found && report_found
            && found.report_descriptor_length != 0) {
        result = found;
        selected = 1;
    }
    if (!selected)
        return ONES_USB_ERR_NOT_FOUND;
    *out = result;
    return ONES_USB_OK;
}

int ones_usb_parse_boot_keyboard(const uint8_t *data, size_t length,
        ones_usb_boot_keyboard_t *out)
{
    if (!data || !out)
        return ONES_USB_ERR_ARGUMENT;
    if (length != 8u || data[1] != 0)
        return ONES_USB_ERR_FORMAT;
    out->modifiers = data[0];
    for (unsigned i = 0; i < 6; i++)
        out->keys[i] = data[2 + i];
    return ONES_USB_OK;
}

int ones_usb_parse_boot_mouse(const uint8_t *data, size_t length,
        ones_usb_boot_mouse_t *out)
{
    if (!data || !out)
        return ONES_USB_ERR_ARGUMENT;
    if (length < 3u || length > 8u || (data[0] & 0xf8u) != 0)
        return ONES_USB_ERR_FORMAT;
    out->buttons = data[0];
    out->x = (int8_t)data[1];
    out->y = (int8_t)data[2];
    out->wheel = length >= 4u ? (int8_t)data[3] : 0;
    return ONES_USB_OK;
}
