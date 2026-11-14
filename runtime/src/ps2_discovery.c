#include "ps2_discovery.h"

#include <stddef.h>

#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/utilities.h>
#include <uacpi/uacpi.h>

#include "uacpi_osl.h"

typedef struct resource_accumulator {
    ones_ps2_resources_t *out;
    int has_irq;
} resource_accumulator_t;

static int bytes_equal(const char *left, const char *right, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (left[i] != right[i])
            return 0;
    return 1;
}

static void record_io(ones_ps2_resources_t *out, uint64_t base, uint64_t length)
{
    /* 超过两个范围就丢弃：控制器只有数据/命令两个端口，多出来的不是它的。 */
    if (out->io_count >= ONES_PS2_MAX_IO || length == 0)
        return;
    out->io[out->io_count].base = base;
    out->io[out->io_count].length = length;
    out->io_count++;
}

static uacpi_iteration_decision collect_resource(void *user,
        uacpi_resource *resource)
{
    resource_accumulator_t *acc = user;
    switch (resource->type) {
    case UACPI_RESOURCE_TYPE_IO:
        record_io(acc->out, resource->io.minimum, resource->io.length);
        break;
    case UACPI_RESOURCE_TYPE_FIXED_IO:
        record_io(acc->out, resource->fixed_io.address,
            resource->fixed_io.length);
        break;
    case UACPI_RESOURCE_TYPE_IRQ:
        if (resource->irq.num_irqs) {
            acc->out->irq = resource->irq.irqs[0];
            acc->out->trigger = resource->irq.triggering;
            acc->out->polarity = resource->irq.polarity;
            acc->has_irq = 1;
        }
        break;
    case UACPI_RESOURCE_TYPE_EXTENDED_IRQ:
        if (resource->extended_irq.num_irqs) {
            acc->out->irq = resource->extended_irq.irqs[0];
            acc->out->trigger = resource->extended_irq.triggering;
            acc->out->polarity = resource->extended_irq.polarity;
            acc->has_irq = 1;
        }
        break;
    default:
        break;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

typedef struct find_context {
    uacpi_namespace_node *keyboard;
    uacpi_namespace_node *mouse;
} find_context_t;

static int hid_matches(uacpi_namespace_node *node, const char *hid,
        size_t length)
{
    uacpi_id_string *value = NULL;
    if (uacpi_eval_hid(node, &value) != UACPI_STATUS_OK || !value)
        return 0;
    int match = value->value && value->size >= length
        && bytes_equal(value->value, hid, length);
    uacpi_free_id_string(value);
    return match;
}

static uacpi_iteration_decision find_ps2_devices(void *user,
        uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    find_context_t *ctx = user;
    uacpi_object_type type = UACPI_OBJECT_UNINITIALIZED;
    if (uacpi_namespace_node_type(node, &type) != UACPI_STATUS_OK
            || type != UACPI_OBJECT_DEVICE)
        return UACPI_ITERATION_DECISION_CONTINUE;
    if (!ctx->keyboard && hid_matches(node, "PNP0303", 7))
        ctx->keyboard = node;
    if (!ctx->mouse && hid_matches(node, "PNP0F13", 7))
        ctx->mouse = node;
    if (ctx->keyboard && ctx->mouse)
        return UACPI_ITERATION_DECISION_BREAK;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static int collect_device(uacpi_namespace_node *node, ones_ps2_resources_t *out)
{
    uacpi_resources *resources = NULL;
    if (uacpi_get_current_resources(node, &resources) != UACPI_STATUS_OK
            || !resources)
        return -14;
    resource_accumulator_t acc = {.out = out};
    uacpi_status status = uacpi_for_each_resource(resources, collect_resource,
        &acc);
    uacpi_free_resources(resources);
    if (status != UACPI_STATUS_OK)
        return -15;
    out->present = 1;
    return acc.has_irq ? 0 : -16;
}

int ones_firmware_discover_ps2(uint64_t window_handle, uint32_t region_count,
        uint64_t rsdp_physical, ones_ps2_discovery_t *out)
{
    if (!out || !window_handle || !region_count || !rsdp_physical)
        return -1;
    *out = (ones_ps2_discovery_t){0};
    if (ones_firmware_window_configure(window_handle, region_count,
            rsdp_physical) != 0)
        return -2;
    if (ones_uacpi_heap_init() != 0)
        return -3;

    uacpi_status status = uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE
        | UACPI_FLAG_BAD_CSUM_FATAL | UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL
        | UACPI_FLAG_PROACTIVE_TBL_CSUM);
    if (status != UACPI_STATUS_OK)
        return -10;
    status = uacpi_namespace_load();
    if (status != UACPI_STATUS_OK)
        return -11;

    find_context_t ctx = {0};
    status = uacpi_namespace_for_each_child_simple(uacpi_namespace_root(),
        find_ps2_devices, &ctx);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
        return -12;
    if (!ctx.keyboard)
        return -13;

    int ret = collect_device(ctx.keyboard, &out->keyboard);
    if (ret != 0)
        return ret;
    /* 键盘没有端口就不是控制器；指针缺席不算错误。 */
    if (out->keyboard.io_count == 0)
        return -15;

    if (ctx.mouse) {
        ret = collect_device(ctx.mouse, &out->mouse);
        if (ret != 0 && ret != -16)
            return ret;
    }
    return 0;
}
