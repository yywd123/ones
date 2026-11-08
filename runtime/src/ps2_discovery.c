#include "ps2_discovery.h"

#include <stddef.h>

#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/utilities.h>
#include <uacpi/uacpi.h>

#include "uacpi_osl.h"

typedef struct resource_accumulator {
    ones_ps2_discovery_t *out;
    int has_irq;
} resource_accumulator_t;

static int bytes_equal(const char *left, const char *right, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (left[i] != right[i])
            return 0;
    return 1;
}

static void record_io(ones_ps2_discovery_t *out, uint64_t base, uint64_t length)
{
    /* 超过两个范围就丢弃：控制器只有数据/命令两个端口，多出来的不是它的。 */
    if (out->io_count >= 2 || length == 0)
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
    uacpi_namespace_node *device;
} find_context_t;

static uacpi_iteration_decision find_pnp0303(void *user,
        uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    find_context_t *ctx = user;
    uacpi_object_type type = UACPI_OBJECT_UNINITIALIZED;
    if (uacpi_namespace_node_type(node, &type) != UACPI_STATUS_OK
            || type != UACPI_OBJECT_DEVICE)
        return UACPI_ITERATION_DECISION_CONTINUE;
    uacpi_id_string *hid = NULL;
    if (uacpi_eval_hid(node, &hid) != UACPI_STATUS_OK || !hid)
        return UACPI_ITERATION_DECISION_CONTINUE;
    int match = hid->value && hid->size >= 7
        && bytes_equal(hid->value, "PNP0303", 7);
    uacpi_free_id_string(hid);
    if (!match)
        return UACPI_ITERATION_DECISION_CONTINUE;
    ctx->device = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

int ones_firmware_discover_ps2_keyboard(uint64_t window_handle,
        uint32_t region_count, uint64_t rsdp_physical,
        ones_ps2_discovery_t *out)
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
        find_pnp0303, &ctx);
    if ((status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
            || !ctx.device)
        return -12;
    uacpi_resources *resources = NULL;
    if (uacpi_get_current_resources(ctx.device, &resources) != UACPI_STATUS_OK
            || !resources)
        return -14;
    resource_accumulator_t acc = {.out = out};
    status = uacpi_for_each_resource(resources, collect_resource, &acc);
    uacpi_free_resources(resources);
    if (status != UACPI_STATUS_OK || out->io_count == 0 || !acc.has_irq)
        return -15;
    return 0;
}
