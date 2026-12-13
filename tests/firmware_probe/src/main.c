/*
 * ones firmware probe：用 guest uACPI 从真实 namespace 发现 COM2。
 * 只读 _HID/_UID/_CRS，不做 PCI/IO 访问，不发布设备。
 */
#include <stdint.h>
#include <stddef.h>

#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/utilities.h>
#include <uacpi/uacpi.h>

#include <zero/experimental/construction.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/runtime.h>

#include "serial.h"

static ones_serial_t g_log;

#include "uacpi_osl.h"

typedef struct com2_resources {
    uint64_t io_base;
    uint64_t io_length;
    uint64_t irq;
    uint8_t trigger;
    uint8_t polarity;
    int has_io;
    int has_irq;
} com2_resources_t;

static int bytes_equal(const char *left, const char *right, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (left[i] != right[i])
            return 0;
    return 1;
}

static uacpi_iteration_decision collect_resource(void *user,
        uacpi_resource *resource)
{
    com2_resources_t *out = user;
    switch (resource->type) {
    case UACPI_RESOURCE_TYPE_IO:
        out->io_base = resource->io.minimum;
        out->io_length = resource->io.length;
        out->has_io = 1;
        break;
    case UACPI_RESOURCE_TYPE_FIXED_IO:
        out->io_base = resource->fixed_io.address;
        out->io_length = resource->fixed_io.length;
        out->has_io = 1;
        break;
    case UACPI_RESOURCE_TYPE_IRQ:
        if (resource->irq.num_irqs) {
            out->irq = resource->irq.irqs[0];
            out->trigger = resource->irq.triggering;
            out->polarity = resource->irq.polarity;
            out->has_irq = 1;
        }
        break;
    case UACPI_RESOURCE_TYPE_EXTENDED_IRQ:
        if (resource->extended_irq.num_irqs) {
            out->irq = resource->extended_irq.irqs[0];
            out->trigger = resource->extended_irq.triggering;
            out->polarity = resource->extended_irq.polarity;
            out->has_irq = 1;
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

static uacpi_iteration_decision find_pnp0501(void *user,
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
    int match = hid->value && hid->size >= 8
        && bytes_equal(hid->value, "PNP0501", 7);
    uacpi_free_id_string(hid);
    if (!match)
        return UACPI_ITERATION_DECISION_CONTINUE;
    ctx->device = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

static void debug_text(const char *text, uint64_t length)
{
    ones_serial_write(&g_log, text, length);
}


__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
    long pio_space = zero_syscall6(
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, 0, 0, 0, 0, 0);
    if (pio_space < 0 || ones_serial_open(&g_log, pio_space, 0x2f8u) < 0)
        process_exit(0x7f0);   /* 日志通道拿不到就是测试设施坏了 */
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0)
        process_exit(2);
    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find((const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle || !fw->region_count || !fw->rsdp_physical)
        process_exit(3);
    if (ones_firmware_window_configure(fw->handle, fw->region_count,
            fw->rsdp_physical) != 0)
        process_exit(7);
    if (ones_uacpi_heap_init() != 0)
        process_exit(8);

    uacpi_status status = uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE
        | UACPI_FLAG_BAD_CSUM_FATAL | UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL
        | UACPI_FLAG_PROACTIVE_TBL_CSUM);
    if (status != UACPI_STATUS_OK)
        process_exit(20 + (uint64_t)status);
    status = uacpi_namespace_load();
    if (status != UACPI_STATUS_OK)
        process_exit(40 + (uint64_t)status);

    find_context_t ctx = {0};
    status = uacpi_namespace_for_each_child_simple(uacpi_namespace_root(),
        find_pnp0501, &ctx);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
        process_exit(50 + (uint64_t)status);
    if (!ctx.device)
        process_exit(60);

    uint64_t uid = 0;
    if (uacpi_eval_simple_integer(ctx.device, "_UID", &uid) != UACPI_STATUS_OK
            || uid != 2)
        process_exit(61);
    uacpi_resources *resources = NULL;
    if (uacpi_get_current_resources(ctx.device, &resources) != UACPI_STATUS_OK
            || !resources)
        process_exit(62);
    com2_resources_t found = {0};
    status = uacpi_for_each_resource(resources, collect_resource, &found);
    uacpi_free_resources(resources);
    if (status != UACPI_STATUS_OK || !found.has_io || !found.has_irq)
        process_exit(63);
    if (found.io_base != 0x2f8 || found.io_length != 8 || found.irq != 3)
        process_exit(64);

    static const char com2_line[] = "ones: PNP0501 COM2 io=0x2f8/8 irq=3\n";
    debug_text(com2_line, sizeof(com2_line) - 1);
    (void)zero_syscall6(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
