/*
 * ones PS/2 probe：guest uACPI 发现 PNP0303，再用公开 PUBLISH ABI 发布它，
 * 最后从 catalog 读回 locator，确认身份是固件给的、端口只是资源。
 *
 * 本切片不 claim、不访问 IO：claim 之后 child 通过 PIO cap 读控制器是下一步。
 */
#include <stdint.h>
#include <stddef.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/firmware_window.h>
#include <zero/runtime.h>

#include <uacpi/resources.h>

#include "ps2_discovery.h"
#include "uacpi_osl.h"

static void debug_text(const char *text, uint64_t length)
{
    (void)zero_syscall6(SYSCALL_DEBUG_WRITE, (uintptr_t)text, length,
        0, 0, 0, 0);
}

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f)
{
    return zero_syscall6(number, a, b, c, d, e, f);
}

static uint64_t hid_pnp0303(void)
{
    return ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_HID(
        'P', 'N', 'P', '0', '3', '0', '3', 0);
}

static int publish_keyboard(uint64_t catalog, const ones_ps2_discovery_t *found)
{
    zero_experimental_device_publish_request_t request;
    __builtin_memset(&request, 0, sizeof(request));
    request.size = sizeof(request);
    request.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
    request.flags = ZERO_EXPERIMENTAL_DEVICE_FLAG_PRESENT
        | ZERO_EXPERIMENTAL_DEVICE_FLAG_CLAIMABLE;
    request.class_identity.low
        = ZERO_EXPERIMENTAL_DEVICE_CLASS_LEGACY_PS2_KEYBOARD_LOW;
    request.class_identity.high
        = ZERO_EXPERIMENTAL_DEVICE_CLASS_LEGACY_PS2_KEYBOARD_HIGH;
    /* 固件没有声明 _UID 的键盘：uid = 0、声明位为 0。 */
    request.locator.kind
        = ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE;
    request.locator.firmware_hid = hid_pnp0303();
    request.locator.firmware_uid = 0;
    request.locator.firmware_flags = 0;
    request.property_count = 1;
    request.properties[0].namespace_id
        = ZERO_EXPERIMENTAL_DEVICE_PROPERTY_NAMESPACE_PLATFORM;
    request.properties[0].key
        = ZERO_EXPERIMENTAL_DEVICE_PROPERTY_PLATFORM_INSTANCE;
    request.properties[0].value
        = ZERO_EXPERIMENTAL_DEVICE_PLATFORM_INSTANCE_PS2_KEYBOARD;

    /*
     * 三个资源、key 递增：0x60 与 0x64 是两个独立单字节端口，
     * IRQ 1 是 edge/high。顺序按端口号，不假设固件给的顺序。
     */
    const uint64_t ports[2] = {
        found->io[0].base < found->io[1].base
            ? found->io[0].base : found->io[1].base,
        found->io[0].base < found->io[1].base
            ? found->io[1].base : found->io[0].base,
    };
    request.resource_count = 3;
    for (unsigned i = 0; i < 2; i++) {
        unsigned slot = i == 0 ? 0 : 2;
        request.resources[slot].key = i == 0 ? 11 : 13;
        request.resources[slot].length = 1;
        request.resources[slot].operation_rights
            = ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK;
        request.resources[slot].minimum_granularity = 1;
        request.resources[slot].policy0
            = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_8;
        request.resources[slot].type
            = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO;
        request.resources[slot].detail0 = ports[i];
        request.resources[slot].detail1 = 1;
        request.resources[slot].detail2
            = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_8;
    }
    request.resources[1].key = 12;
    request.resources[1].length = 1;
    request.resources[1].operation_rights
        = ZERO_EXPERIMENTAL_DEVICE_IRQ_RIGHT_MASK;
    request.resources[1].minimum_granularity = 1;
    request.resources[1].policy0
        = ZERO_EXPERIMENTAL_DEVICE_IRQ_POLICY_EDGE_COUNT;
    request.resources[1].type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ;
    request.resources[1].detail0 = ZERO_EXPERIMENTAL_DEVICE_IRQ_ROUTE_GSI;
    request.resources[1].detail1 = found->irq;
    request.resources[1].detail2 = ZERO_EXPERIMENTAL_DEVICE_IRQ_TRIGGER_EDGE;
    request.resources[1].detail3 = ZERO_EXPERIMENTAL_DEVICE_IRQ_POLARITY_HIGH;

    long publish = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
        catalog, (uint64_t)&request, 0, 0, 0, 0);
    return publish == 0 ? 0 : (int)publish;
}

/* 读回一条 view：确认 locator 是固件身份、证据是 provider-attested。 */
static int verify_view(uint64_t view, unsigned *pio_seen, unsigned *irq_seen,
                       int *matched)
{
    uint32_t cursor = 0;
    unsigned locators = 0, summaries = 0;
    for (;;) {
        alignas(8) unsigned char record[128];
        long span = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_VIEW_DESCRIBE,
            view, cursor, (uint64_t)record, sizeof(record), 0, 0);
        if (span == 0)
            break;
        if (span < (long)sizeof(zero_experimental_device_record_header_t)
                || span > (long)sizeof(record) || (span & 7))
            return -1;
        zero_experimental_device_record_header_t *header =
            (zero_experimental_device_record_header_t *)record;
        if (header->size == 0 || header->size > (uint32_t)span
                || ((header->size + 7U) & ~7U) != (uint32_t)span)
            return -1;
        if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_DEVICE_SUMMARY) {
            summaries++;
        } else if (header->type
                == ZERO_EXPERIMENTAL_DEVICE_RECORD_DEVICE_LOCATOR) {
            if (++locators != 1
                || header->size
                    != sizeof(zero_experimental_device_locator_record_t))
                return -1;
            zero_experimental_device_locator_record_t *locator =
                (zero_experimental_device_locator_record_t *)record;
            if (locator->kind
                    != ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE
                || locator->firmware_hid != hid_pnp0303()
                || locator->firmware_uid != 0
                || locator->firmware_flags != 0)
                return 1;
            /*
             * Kernel 读不了 _CRS，固件身份只能由 provider 担保；
             * 这里正是要固定这条：evidence 不许被写成 KERNEL_VERIFIED。
             */
            if (locator->evidence
                    != ZERO_EXPERIMENTAL_DEVICE_LOCATOR_EVIDENCE_PROVIDER_ATTESTED)
                return -1;
            *matched = 1;
        } else if (header->type
                == ZERO_EXPERIMENTAL_DEVICE_RECORD_VIEW_RESOURCE) {
            zero_experimental_device_view_resource_record_t *resource =
                (zero_experimental_device_view_resource_record_t *)record;
            if (resource->resource_type == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO)
                (*pio_seen)++;
            else if (resource->resource_type
                    == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ)
                (*irq_seen)++;
        }
        cursor += (uint32_t)span;
    }
    if (summaries != 1 || locators != 1)
        return -1;
    return 0;
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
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

    ones_ps2_discovery_t found;
    int ret = ones_firmware_discover_ps2_keyboard(fw->handle,
        fw->region_count, fw->rsdp_physical, &found);
    if (ret != 0)
        process_exit(100 + (uint64_t)(-ret));

    /*
     * 断言 QEMU q35 的实际形状：数据端口 0x60、命令端口 0x64、IRQ 1。
     * 顺序不假设——固件给的顺序是什么就按什么记录，这里只校验集合。
     */
    if (found.io_count != 2)
        process_exit(120);
    uint64_t low = found.io[0].base < found.io[1].base
        ? found.io[0].base : found.io[1].base;
    uint64_t high = found.io[0].base < found.io[1].base
        ? found.io[1].base : found.io[0].base;
    if (low != 0x60 || high != 0x64)
        process_exit(121);
    if (found.io[0].length != 1 || found.io[1].length != 1)
        process_exit(122);
    if (found.irq != 1)
        process_exit(123);
    /* IRQNoFlags 是 edge、active high；与 COM2 的 level/high 不同。 */
    if (found.trigger != UACPI_TRIGGERING_EDGE
            || found.polarity != UACPI_POLARITY_ACTIVE_HIGH)
        process_exit(124);

    long catalog = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_OPEN,
        0, 0, 0, 0, 0, 0);
    if (catalog < 0)
        process_exit(130);
    ret = publish_keyboard((uint64_t)catalog, &found);
    if (ret != 0)
        process_exit(140 + (uint64_t)(-ret));

    long scan = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_SCAN,
        catalog, 0, 0, 0, 0, 0);
    if (scan < 0)
        process_exit(131);

    int matched = 0;
    for (;;) {
        zero_experimental_device_scan_next_descriptor_t next = {
            .size = sizeof(next),
            .epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH,
        };
        long item = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_SCAN_NEXT, scan,
            (uint64_t)&next, 0, 0, 0, 0);
        if (item == ZERO_EXPERIMENTAL_DEVICE_SCAN_END)
            break;
        if (item != ZERO_EXPERIMENTAL_DEVICE_SCAN_ITEM || !next.view_handle)
            process_exit(132);
        unsigned pio_seen = 0, irq_seen = 0;
        int is_ours = 0;
        int rc = verify_view(next.view_handle, &pio_seen, &irq_seen, &is_ours);
        if (rc < 0)
            process_exit(133);
        if (is_ours) {
            if (matched)
                process_exit(134);
            /* 两个单字节端口 + 一个 IRQ，正是 PS/2 控制器的形状。 */
            if (pio_seen != 2 || irq_seen != 1)
                process_exit(135);
            matched = 1;
        }
        if (invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0))
            process_exit(136);
    }
    if (invoke(SYSCALL_CAP_CLOSE, scan, 0, 0, 0, 0, 0))
        process_exit(137);
    if (!matched)
        process_exit(138);
    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)catalog, 0, 0, 0, 0, 0))
        process_exit(139);

    debug_text("ones: PNP0303 published, locator=hid/uid, io=0x60,0x64 irq=1 edge\n", 66);
    (void)invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
