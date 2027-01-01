#include "xhci.h"

int ones_xhci_enumerate_hid(ones_xhci_controller_t *controller,
        ones_usb_device_desc_t *out_device, ones_usb_hid_info_t *out_hid)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = &core->devices[core->active_device];
    if (!dev->ep0_ready)
        return ONES_XHCI_ERR_STATE;
    uint8_t *data = core->roles[ONES_XHCI_ROLE_EP0_DATA].cpu;
    if (!data)
        return ONES_XHCI_ERR_ARGUMENT;

    int ret = ones_xhci_get_descriptor(controller, 1, 0, 0, 18);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_usb_device_desc_t device;
    ret = ones_usb_parse_device_descriptor(data, 18, &device);
    if (ret != ONES_USB_OK)
        return ret;
    if (device.bMaxPacketSize0 != dev->ep0_max_packet) {
        ret = ones_xhci_set_ep0_max_packet(controller, device.bMaxPacketSize0);
        if (ret != ONES_XHCI_OK)
            return ret;
    }

    ret = ones_xhci_get_descriptor(controller, 2, 0, 0, 9);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (data[0] < 9u || data[1] != 2u)
        return ONES_USB_ERR_FORMAT;
    uint16_t total = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    if (total < 9u || total > ONES_XHCI_PAGE_SIZE)
        return ONES_USB_ERR_UNSUPPORTED;
    if (total > 9u) {
        ret = ones_xhci_get_descriptor(controller, 2, 0, 0, total);
        if (ret != ONES_XHCI_OK)
            return ret;
    }
    ones_usb_hid_info_t hid;
    ret = ones_usb_find_hid_interface(data, total, &hid);
    if (ret != ONES_USB_OK)
        return ret;

    ret = ones_xhci_set_configuration(controller, hid.configuration_value);
    if (ret != ONES_XHCI_OK)
        return ret;
    ret = ones_xhci_set_hid_protocol(controller, hid.interface_number, 0);
    if (ret != ONES_XHCI_OK)
        return ret;
    ret = ones_xhci_set_hid_idle(controller, hid.interface_number, 0);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (hid.report_descriptor_length > ONES_XHCI_PAGE_SIZE)
        return ONES_USB_ERR_UNSUPPORTED;
    ret = ones_xhci_control_transfer(controller, 0x81u, 6u, 0x2200u,
        hid.interface_number, hid.report_descriptor_length);
    if (ret != ONES_XHCI_OK)
        return ret;
    ret = ones_xhci_configure_hid_ep1(controller, dev->ep0_slot_id,
        hid.endpoint_address, hid.max_packet, hid.interval_usb);
    if (ret != ONES_XHCI_OK)
        return ret;

    if (out_device)
        *out_device = device;
    if (out_hid)
        *out_hid = hid;
    return ONES_XHCI_OK;
}

int ones_xhci_read_boot_keyboard(ones_xhci_controller_t *controller,
        ones_usb_boot_keyboard_t *out)
{
    if (!controller || !out)
        return ONES_XHCI_ERR_ARGUMENT;
    int ret = ones_xhci_ep1_interrupt_in(controller, 8);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_controller_core_t *core = &controller->core;
    unsigned report_role = core->active_device ? ONES_XHCI_ROLE_DEV1_EP1_REPORT
        : ONES_XHCI_ROLE_EP1_REPORT;
    const uint8_t *report = core->roles[report_role].cpu;
    if (!report)
        return ONES_XHCI_ERR_ARGUMENT;
    return ones_usb_parse_boot_keyboard(report, 8, out);
}

int ones_xhci_read_boot_mouse(ones_xhci_controller_t *controller,
        ones_usb_boot_mouse_t *out)
{
    if (!controller || !out)
        return ONES_XHCI_ERR_ARGUMENT;
    int ret = ones_xhci_ep1_interrupt_in(controller, 3);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_controller_core_t *core = &controller->core;
    unsigned report_role = core->active_device ? ONES_XHCI_ROLE_DEV1_EP1_REPORT
        : ONES_XHCI_ROLE_EP1_REPORT;
    const uint8_t *report = core->roles[report_role].cpu;
    if (!report)
        return ONES_XHCI_ERR_ARGUMENT;
    return ones_usb_parse_boot_mouse(report, 3, out);
}
