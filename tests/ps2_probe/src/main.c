/*
 * ones PS/2 probe：guest uACPI 发现 PNP0303 → root 用公开 PUBLISH ABI 发布它
 * → 从 catalog 读回固件身份 → 为 INERT child 认领 0x60/0x64 与 IRQ1 → child
 * 用安装到它表里的两个 PIO cap 初始化 i8042，ARM IRQ 1，等到一次投递之后
 * 才从数据端口取出 QMP 注入的 Set 2 make code。
 *
 * 本切片证明的是“一次真实 IRQ 投递 + 投递记录可读 + ACK 清 outstanding”，
 * 不是多事件流，也不是扫描码解析器。
 */
#include <stdint.h>
#include <stddef.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/wait.h>
#include <zero/runtime.h>

#include <uacpi/resources.h>

#include "child_image.h"
#include "client_image.h"
#include "keyboard.h"
#include "probe_boot.h"
#include "ps2_discovery.h"
#include "uacpi_osl.h"

#define CHILD_CODE_VA UINT64_C(0x400000)
#define CHILD_STACK_VA UINT64_C(0x4800000)
#define CHILD_BOOT_VA UINT64_C(0x4900000)
#define PARENT_CODE_VA UINT64_C(0x4a00000)
#define PARENT_BOOT_VA UINT64_C(0x4b00000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)

#define REQUEST_IDENTITY_LOW UINT64_C(0x4f4e455350533243)
/* 重新 claim 用新的 request identity：失败过的提案不重复使用同一身份。 */
#define RECLAIM_IDENTITY_LOW UINT64_C(0x4f4e45535053324c)
#define REQUEST_IDENTITY_SALT UINT64_C(0x5aa5c33c3ca55aa5)
#define MANAGER_CONTROL_TAG UINT64_C(0x4f4e455350533244)
#define TARGET_BUNDLE_TAG UINT64_C(0x4f4e455350533245)
#define PS2_DATA_INSTALL_TAG UINT64_C(0x4f4e455350533246)
#define PS2_IRQ_INSTALL_TAG UINT64_C(0x4f4e455350533247)
#define PS2_STATUS_INSTALL_TAG UINT64_C(0x4f4e455350533248)
#define CHILD_AUDIT_COOKIE UINT64_C(0x4f4e455350533249)
#define CLIENT_AUDIT_COOKIE UINT64_C(0x4f4e45535053324a)
#define SPARE_AUDIT_COOKIE UINT64_C(0x4f4e45535053324b)
/* 事件通道容量：事件按 16 字节 inline 记录传输。 */
#define EVENT_QUEUE_DEPTH 16

#define PROPOSAL_TTL_NS UINT64_C(3000000000)
/* child 侧等投递的预算：QMP 注入每秒一次，给足覆盖启动抖动的时间。 */
#define CHILD_IRQ_WAIT_BUDGET_NS UINT64_C(15000000000)
/* 父进程等待必须大于 child 自己的等待预算。 */
#define WAIT_BUDGET_NS UINT64_C(25000000000)
/* client 收事件的预算：与 driver 的投递预算对齐。 */
#define CLIENT_WAIT_BUDGET_NS UINT64_C(15000000000)

typedef struct ps2_profile {
    zero_experimental_device_profile_header_record_t header;
    zero_experimental_device_profile_resource_request_record_t resources[3];
} ps2_profile_t;

typedef struct inspect_result {
    uint64_t data_key;
    uint64_t status_key;
    uint64_t irq_key;
} inspect_result_t;

typedef struct claim_handles {
    uint64_t receipt;
    uint64_t control;
    uint64_t bundle;
    uint64_t data_pio;
    uint64_t status_pio;
    uint64_t irq;
} claim_handles_t;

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

static void zero_bytes(void *pointer, uint64_t bytes)
{
    volatile unsigned char *out = (volatile unsigned char *)pointer;
    while (bytes--) *out++ = 0;
}

static __attribute__((noreturn)) void fail(uint64_t status, long child)
{
    if (child > 0) {
        invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_TERMINATE, child,
               status, 0, 0, 0, 0);
        long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (now >= 0) {
            zero_experimental_wait_process_wait_descriptor_t wait = {
                .size = sizeof(wait),
                .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
                .deadline_ns = (uint64_t)now + WAIT_BUDGET_NS,
            };
            invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, child,
                   (uint64_t)&wait, 0, 0, 0, 0);
        }
    }
    process_exit(status);
}

static uint64_t hid_pnp0303(void)
{
    return ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_HID(
        'P', 'N', 'P', '0', '3', '0', '3', 0);
}

static int publish_keyboard(uint64_t catalog, const ones_ps2_resources_t *found)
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

/*
 * 读回一条 view。
 * 返回 1：这是 PNP0303，并给出两个端口与 IRQ 的 resource key。
 * 返回 0：不是它。
 * 返回 -1：记录 framing 或该设备自身不变量不成立。
 */
static int inspect_view(uint64_t view, inspect_result_t *out)
{
    uint32_t cursor = 0;
    unsigned summaries = 0, locators = 0;
    unsigned pio_resources = 0, irq_resources = 0, pio_details = 0;
    int ours = 0;
    uint64_t data_key = 0, status_key = 0, irq_key = 0;
    zero_bytes(out, sizeof(*out));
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
            if (++summaries != 1
                || header->size != sizeof(zero_experimental_device_summary_record_t))
                return -1;
        } else if (header->type
                == ZERO_EXPERIMENTAL_DEVICE_RECORD_DEVICE_LOCATOR) {
            if (++locators != 1
                || header->size
                    != sizeof(zero_experimental_device_locator_record_t))
                return -1;
            zero_experimental_device_locator_record_t *locator =
                (zero_experimental_device_locator_record_t *)record;
            if (locator->kind
                    == ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE
                && locator->firmware_hid == hid_pnp0303()
                && locator->firmware_uid == 0
                && locator->firmware_flags == 0) {
                /*
                 * Kernel 读不了 _CRS，固件身份只能由 provider 担保；这里正是要
                 * 固定这条：evidence 不许被写成 KERNEL_VERIFIED。
                 */
                if (locator->evidence
                        != ZERO_EXPERIMENTAL_DEVICE_LOCATOR_EVIDENCE_PROVIDER_ATTESTED)
                    return -1;
                ours = 1;
            }
        } else if (header->type
                == ZERO_EXPERIMENTAL_DEVICE_RECORD_VIEW_RESOURCE) {
            if (header->size
                    != sizeof(zero_experimental_device_view_resource_record_t))
                return -1;
            zero_experimental_device_view_resource_record_t *resource =
                (zero_experimental_device_view_resource_record_t *)record;
            if (resource->logical_length != 1)
                return -1;
            if (resource->resource_type == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO)
                pio_resources++;
            else if (resource->resource_type
                    == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ) {
                if (++irq_resources != 1)
                    return -1;
                irq_key = resource->resource_key;
            }
        } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_PIO_DETAIL) {
            if (header->size
                    != sizeof(zero_experimental_device_pio_detail_record_t))
                return -1;
            zero_experimental_device_pio_detail_record_t *detail =
                (zero_experimental_device_pio_detail_record_t *)record;
            if (detail->length != 1)
                return -1;
            if (++pio_details > 2)
                return -1;
            if (detail->base == 0x60)
                data_key = detail->resource_key;
            else if (detail->base == 0x64)
                status_key = detail->resource_key;
            else
                return -1;
        }
        cursor += (uint32_t)span;
    }
    if (summaries != 1 || locators != 1)
        return -1;
    if (!ours)
        return 0;
    if (pio_resources != 2 || irq_resources != 1 || pio_details != 2
            || data_key == 0 || status_key == 0 || irq_key == 0
            || data_key == status_key)
        return -1;
    out->data_key = data_key;
    out->status_key = status_key;
    out->irq_key = irq_key;
    return 1;
}

static zero_experimental_device_profile_resource_request_record_t
pio_request(uint64_t key, uint64_t tag)
{
    return (zero_experimental_device_profile_resource_request_record_t) {
        .header = {
            .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_RESOURCE_REQUEST,
            .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
            .size = sizeof(zero_experimental_device_profile_resource_request_record_t),
        },
        .view_resource_key = key,
        .expected_resource_type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO,
        .requirement = ZERO_EXPERIMENTAL_DEVICE_REQUIREMENT_REQUIRED,
        .requested_operation_rights = ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK,
        .requested_length = 1,
        /* 发布的 policy0 就是 WIDTH_8；请求只能是它的子集。 */
        .type_request_word0 = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_8,
        .output_install_tag = tag,
    };
}

/*
 * profile 的 resources 必须按 view_resource_key 严格递增，否则 Kernel 以 -EINVAL
 * 拒绝。key 由发布方给出，这里不假设哪个端口先被编号。
 */
static void build_profile(ps2_profile_t *profile, uint64_t child_identity,
                          const inspect_result_t *keys, uint64_t identity_low)
{
    zero_bytes(profile, sizeof(*profile));
    profile->header = (zero_experimental_device_profile_header_record_t) {
        .header = {
            .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_HEADER,
            .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
            .size = sizeof(profile->header),
        },
        .request_identity = {
            .low = identity_low,
            .high = child_identity ^ REQUEST_IDENTITY_SALT,
        },
        .resource_request_count = 3,
        .manager_control_install_tag = MANAGER_CONTROL_TAG,
        .target_bundle_install_tag = TARGET_BUNDLE_TAG,
    };
    zero_experimental_device_profile_resource_request_record_t requests[3] = {
        pio_request(keys->data_key, PS2_DATA_INSTALL_TAG),
        {
            .header = {
                .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_RESOURCE_REQUEST,
                .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
                .size = sizeof(zero_experimental_device_profile_resource_request_record_t),
            },
            .view_resource_key = keys->irq_key,
            .expected_resource_type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ,
            .requirement = ZERO_EXPERIMENTAL_DEVICE_REQUIREMENT_REQUIRED,
            .requested_operation_rights
                = ZERO_EXPERIMENTAL_DEVICE_IRQ_RIGHT_MASK,
            .requested_length = 1,
            /* IRQ 的 policy0 必须与发布值完全相等。 */
            .type_request_word0
                = ZERO_EXPERIMENTAL_DEVICE_IRQ_POLICY_EDGE_COUNT,
            .output_install_tag = PS2_IRQ_INSTALL_TAG,
        },
        pio_request(keys->status_key, PS2_STATUS_INSTALL_TAG),
    };
    for (unsigned i = 1; i < 3; i++) {
        zero_experimental_device_profile_resource_request_record_t value
            = requests[i];
        unsigned j = i;
        while (j != 0 && value.view_resource_key
                < requests[j - 1].view_resource_key) {
            requests[j] = requests[j - 1];
            j--;
        }
        requests[j] = value;
    }
    for (unsigned i = 0; i < 3; i++)
        profile->resources[i] = requests[i];
}

static int parse_proposal(uint64_t proposal,
                          zero_experimental_device_identity_t request_identity,
                          claim_handles_t *out)
{
    uint32_t cursor = 0;
    unsigned summaries = 0, installs = 0;
    zero_bytes(out, sizeof(*out));
    for (;;) {
        alignas(8) unsigned char record[128];
        long span = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PROPOSAL_DESCRIBE,
            proposal, cursor, (uint64_t)record, sizeof(record), 0, 0);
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
        if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_PROPOSAL_SUMMARY) {
            if (++summaries != 1
                || header->size
                    != sizeof(zero_experimental_device_proposal_summary_record_t))
                return -1;
            zero_experimental_device_proposal_summary_record_t *summary =
                (zero_experimental_device_proposal_summary_record_t *)record;
            if (summary->request_identity.low != request_identity.low
                || summary->request_identity.high != request_identity.high
                || summary->receipt_handle == 0
                || summary->resource_count != 3
                /* control + bundle + 两个端口 + IRQ */
                || summary->output_install_count != 5)
                return -1;
            out->receipt = summary->receipt_handle;
        } else if (header->type
                == ZERO_EXPERIMENTAL_DEVICE_RECORD_PROPOSAL_INSTALL) {
            if (header->size
                    != sizeof(zero_experimental_device_proposal_install_record_t))
                return -1;
            zero_experimental_device_proposal_install_record_t *install =
                (zero_experimental_device_proposal_install_record_t *)record;
            if (install->future_handle == 0)
                return -1;
            ++installs;
            /*
             * 两个 PIO 的 object_kind 相同，只有 install tag 能区分哪个是
             * 数据端口、哪个是命令端口；不要按记录顺序猜。
             */
            if (install->install_tag == PS2_DATA_INSTALL_TAG) {
                if (install->object_kind
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_PIO
                    || install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || install->operation_rights
                        != ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK
                    || out->data_pio != 0)
                    return -1;
                out->data_pio = install->future_handle;
            } else if (install->install_tag == PS2_STATUS_INSTALL_TAG) {
                if (install->object_kind
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_PIO
                    || install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || install->operation_rights
                        != ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK
                    || out->status_pio != 0)
                    return -1;
                out->status_pio = install->future_handle;
            } else if (install->install_tag == PS2_IRQ_INSTALL_TAG) {
                /* child 要用 ARM/WAIT/DELIVERY_READ/ACK，权限必须全给。 */
                if (install->object_kind
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_IRQ
                    || install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || install->operation_rights
                        != ZERO_EXPERIMENTAL_DEVICE_IRQ_RIGHT_MASK
                    || out->irq != 0)
                    return -1;
                out->irq = install->future_handle;
            } else if (install->install_tag == MANAGER_CONTROL_TAG) {
                if (out->control != 0)
                    return -1;
                out->control = install->future_handle;
            } else if (install->install_tag == TARGET_BUNDLE_TAG) {
                if (out->bundle != 0)
                    return -1;
                out->bundle = install->future_handle;
            } else {
                return -1;
            }
        }
        cursor += (uint32_t)span;
    }
    if (summaries != 1 || installs != 5 || out->receipt == 0
        || out->control == 0 || out->bundle == 0
        || out->data_pio == 0 || out->status_pio == 0 || out->irq == 0)
        return -1;
    return 0;
}

static int wait_receipt_state(uint64_t receipt, uint32_t expected,
                              uint64_t deadline)
{
    for (;;) {
        zero_experimental_device_receipt_status_record_t status;
        long bytes = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_RECEIPT_STATE_READ,
            receipt, (uint64_t)&status, sizeof(status), 0, 0, 0);
        if (bytes != (long)sizeof(status)
            || status.header.type
                != ZERO_EXPERIMENTAL_DEVICE_RECORD_RECEIPT_STATUS
            || status.header.size != sizeof(status))
            return -1;
        if (status.state == expected)
            return 0;
        if (status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_ABORTED
            || status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_QUARANTINED
            || status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_REMOVED
            || status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_RELEASED)
            return -1;
        long ret = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_RECEIPT_STATE_WAIT,
            receipt, status.state_sequence, deadline, 0, 0, 0);
        if (ret == -SYSCALL_EAGAIN)
            continue;
        if (ret != 0)
            return -1;
    }
}

typedef struct launch_plan {
    long process;
    const unsigned char *image;
    unsigned image_size;
    const void *boot;
    unsigned boot_size;
} launch_plan_t;

/* 建代码/栈/引导页并把进程拉起来：两个 guest 进程共用这一条形状。 */
static void launch_child(const launch_plan_t *plan, uint64_t fail_base)
{
    if (plan->image_size > ZERO_PAGE_SIZE || plan->boot_size > ZERO_PAGE_SIZE)
        fail(fail_base, plan->process);
    long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL
            | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long stack = invoke(SYSCALL_MEMORY_CREATE, CHILD_STACK_BYTES,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long boot_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (code < 0 || stack < 0 || boot_memory < 0)
        fail(fail_base, plan->process);

    if (invoke(SYSCALL_MEMORY_MAP, code, PARENT_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(fail_base + 1, plan->process);
    for (unsigned i = 0; i < plan->image_size; ++i)
        ((volatile unsigned char *)PARENT_CODE_VA)[i] = plan->image[i];
    if (invoke(SYSCALL_MEMORY_PROTECT, code, MEMORY_PROT_READ, 0, 0, 0, 0)
        || invoke(SYSCALL_MEMORY_SEAL, code, 0, ZERO_PAGE_SIZE,
               MEMORY_SEAL_EXEC_FINAL | MEMORY_SEAL_NO_WRITE, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               code, plan->process, CHILD_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_EXEC, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, code, 0, 0, 0, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               stack, plan->process, CHILD_STACK_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(fail_base + 2, plan->process);

    if (invoke(SYSCALL_MEMORY_MAP, boot_memory, PARENT_BOOT_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(fail_base + 3, plan->process);
    for (unsigned i = 0; i < plan->boot_size; ++i)
        ((volatile unsigned char *)PARENT_BOOT_VA)[i] =
            ((const unsigned char *)plan->boot)[i];
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               boot_memory, plan->process, CHILD_BOOT_VA, MEMORY_PROT_READ, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, boot_memory, 0, 0, 0, 0, 0))
        fail(fail_base + 3, plan->process);

    zero_experimental_construction_thread_create_request_t thread_request = {
        .size = sizeof(thread_request),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .process = (uint64_t)plan->process,
        .instruction_pointer = CHILD_CODE_VA,
        .stack_pointer = CHILD_STACK_VA + CHILD_STACK_BYTES - 16,
        .stack_base = CHILD_STACK_VA,
        .stack_size = CHILD_STACK_BYTES,
        .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START
            | CAP_RIGHT_CLOSE,
        .initial_argument0 = CHILD_BOOT_VA,
        .initial_argument1 = 0,
    };
    long thread = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_CREATE,
        (uint64_t)&thread_request, 0, 0, 0, 0, 0);
    if (thread < 0
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_START, thread,
                  0, 0, 0, 0, 0))
        fail(fail_base + 4, plan->process);
}

/* 等一个 guest 进程退出并核对它确实是那个进程；返回它的退出状态。 */
static uint64_t wait_child_exit(long child, uint64_t identity, uint64_t cookie,
                                uint64_t fail_base)
{
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(fail_base, child);
    zero_experimental_wait_process_wait_descriptor_t wait = {
        .size = sizeof(wait),
        .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
        .deadline_ns = (uint64_t)now + WAIT_BUDGET_NS,
    };
    if (invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, child,
               (uint64_t)&wait, 0, 0, 0, 0)
        || wait.exit_record.record_size != sizeof(wait.exit_record)
        || wait.exit_record.record_version
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_RECORD_VERSION
        || wait.exit_record.reason
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
        || wait.exit_record.process_identity != identity
        || wait.exit_record.audit_cookie != cookie)
        fail(fail_base + 1, child);
    return (uint64_t)wait.exit_record.status;
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_resource_domain || facts.page_size != ZERO_PAGE_SIZE)
        fail(101, 0);
    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find((const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle || !fw->region_count || !fw->rsdp_physical)
        fail(103, 0);

    ones_ps2_discovery_t found;
    int ret = ones_firmware_discover_ps2(fw->handle,
        fw->region_count, fw->rsdp_physical, &found);
    if (ret != 0)
        fail(100 + (uint64_t)(-ret), 0);

    /* QEMU q35 的实际形状：0x60/0x64 各长 1、IRQ 1 为 edge/high。 */
    if (found.keyboard.io_count != 2)
        fail(120, 0);
    uint64_t low = found.keyboard.io[0].base < found.keyboard.io[1].base
        ? found.keyboard.io[0].base : found.keyboard.io[1].base;
    uint64_t high = found.keyboard.io[0].base < found.keyboard.io[1].base
        ? found.keyboard.io[1].base : found.keyboard.io[0].base;
    if (low != 0x60 || high != 0x64)
        fail(121, 0);
    if (found.keyboard.io[0].length != 1 || found.keyboard.io[1].length != 1)
        fail(122, 0);
    if (found.keyboard.irq != 1)
        fail(123, 0);
    if (found.keyboard.trigger != UACPI_TRIGGERING_EDGE
            || found.keyboard.polarity != UACPI_POLARITY_ACTIVE_HIGH)
        fail(124, 0);

    /*
     * 指针设备只读事实：存在、没有 IO 窗口（字节走控制器）、IRQ 12 为 edge/high。
     * 形状不符就停在这里——不按猜测定 backend。
     */
    if (!found.mouse.present)
        fail(160, 0);
    if (found.mouse.io_count != 0)
        fail(161, 0);
    if (found.mouse.irq != 12)
        fail(162, 0);
    if (found.mouse.trigger != UACPI_TRIGGERING_EDGE
            || found.mouse.polarity != UACPI_POLARITY_ACTIVE_HIGH)
        fail(163, 0);

    long catalog = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_OPEN,
        0, 0, 0, 0, 0, 0);
    if (catalog < 0)
        fail(130, 0);
    ret = publish_keyboard((uint64_t)catalog, &found.keyboard);
    if (ret != 0)
        fail(140 + (uint64_t)(-ret), 0);

    long scan = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_SCAN,
        catalog, 0, 0, 0, 0, 0);
    if (scan < 0)
        fail(131, 0);

    uint64_t keyboard_view = 0;
    inspect_result_t keys;
    zero_bytes(&keys, sizeof(keys));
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
            fail(132, 0);
        inspect_result_t candidate;
        int kind = inspect_view(next.view_handle, &candidate);
        if (kind < 0)
            fail(133, 0);
        if (kind == 0) {
            if (invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0))
                fail(134, 0);
            continue;
        }
        if (keyboard_view != 0)
            fail(135, 0);
        keyboard_view = next.view_handle;
        keys = candidate;
        break;
    }
    if (invoke(SYSCALL_CAP_CLOSE, scan, 0, 0, 0, 0, 0) || keyboard_view == 0)
        fail(136, 0);

    uint64_t process_rights
        = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE
        | CAP_RIGHT_CLOSE;
    zero_experimental_construction_process_create_descriptor_t create = {
        .size = sizeof(create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .resource_domain = facts.root_resource_domain,
        .rights = process_rights,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = CHILD_AUDIT_COOKIE,
    };
    long child = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
        (uint64_t)&create, 0, 0, 0, 0, 0);
    if (child < 0)
        fail(109, 0);
    zero_experimental_construction_process_inspect_descriptor_t inspect = {
        .size = sizeof(inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, child,
               (uint64_t)&inspect, 0, 0, 0, 0)
        || inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || inspect.process_identity == 0)
        fail(110, child);

    ps2_profile_t profile;
    build_profile(&profile, inspect.process_identity, &keys,
        REQUEST_IDENTITY_LOW);
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(111, child);
    long proposal = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_PROPOSE,
        catalog, keyboard_view, child, (uint64_t)&profile, sizeof(profile),
        (uint64_t)now + PROPOSAL_TTL_NS);
    if (proposal < 0)
        fail(112, child);

    claim_handles_t handles;
    zero_experimental_device_identity_t request_identity = {
        .low = REQUEST_IDENTITY_LOW,
        .high = inspect.process_identity ^ REQUEST_IDENTITY_SALT,
    };
    if (parse_proposal((uint64_t)proposal, request_identity, &handles) != 0)
        fail(113, child);
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_COMMIT, proposal,
               0, 0, 0, 0, 0))
        fail(114, child);
    if (wait_receipt_state(handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_COMMITTED,
            (uint64_t)now + WAIT_BUDGET_NS) != 0)
        fail(115, child);

    /*
     * R-INPUT-1/R-INPUT-4：端口还被 claim #1 持有时，第二个 claimer 必须失败；
     * revoke 之后同一个 root 必须能重新 claim 同一设备。
     */
    zero_experimental_construction_process_create_descriptor_t spare_create = {
        .size = sizeof(spare_create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .resource_domain = facts.root_resource_domain,
        .rights = process_rights,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = SPARE_AUDIT_COOKIE,
    };
    long spare = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
        (uint64_t)&spare_create, 0, 0, 0, 0, 0);
    if (spare < 0)
        fail(200, child);
    zero_experimental_construction_process_inspect_descriptor_t spare_inspect = {
        .size = sizeof(spare_inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, spare,
               (uint64_t)&spare_inspect, 0, 0, 0, 0)
        || spare_inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || spare_inspect.process_identity == 0)
        fail(201, child);

    ps2_profile_t second_profile;
    build_profile(&second_profile, spare_inspect.process_identity, &keys,
        REQUEST_IDENTITY_LOW);
    long lifecycle_now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (lifecycle_now < 0)
        fail(202, child);
    long second = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_PROPOSE,
        catalog, keyboard_view, spare, (uint64_t)&second_profile,
        sizeof(second_profile), (uint64_t)lifecycle_now + PROPOSAL_TTL_NS);
    if (second < 0)
        fail(203, child);
    /* 端口租约仍属于 claim #1：commit 必须被 Kernel 拒绝。 */
    long second_commit = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_COMMIT,
        second, 0, 0, 0, 0, 0);
    if (second_commit != -SYSCALL_EEXIST)
        fail(300 + (uint64_t)(-second_commit), child);


    /*
     * 事件出口：driver 发、client 收。root 只做组合：它建 endpoint，
     * 给两个进程各派生一份衰减后的 cap，自己不保留 SEND/RECEIVE。
     */
    zero_experimental_endpoint_create_descriptor_t endpoint_create = {
        .size = sizeof(endpoint_create),
        .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        .queue_depth = EVENT_QUEUE_DEPTH,
        .maximum_inline_bytes = sizeof(ones_ps2_event_t),
        .maximum_queued_inline_bytes = EVENT_QUEUE_DEPTH * sizeof(ones_ps2_event_t),
        .rights = ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND
            | ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE
            | ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SHUTDOWN
            | CAP_RIGHT_DUPLICATE | CAP_RIGHT_CLOSE,
        .capability_flags = CAP_ENTRY_DELEGATABLE,
        .resource_domain = facts.root_resource_domain,
        .lifetime_owner_process = 0,
    };
    long endpoint = invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_CREATE,
        (uint64_t)&endpoint_create, 0, 0, 0, 0, 0);
    if (endpoint < 0)
        fail(150, child);

    zero_experimental_construction_process_create_descriptor_t client_create = {
        .size = sizeof(client_create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .resource_domain = facts.root_resource_domain,
        .rights = process_rights,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = CLIENT_AUDIT_COOKIE,
    };
    long client = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
        (uint64_t)&client_create, 0, 0, 0, 0, 0);
    if (client < 0)
        fail(151, child);
    zero_experimental_construction_process_inspect_descriptor_t client_inspect = {
        .size = sizeof(client_inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, client,
               (uint64_t)&client_inspect, 0, 0, 0, 0)
        || client_inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || client_inspect.process_identity == 0)
        fail(152, child);

    long driver_event = invoke(SYSCALL_CAP_DERIVE, endpoint, child,
        ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND | CAP_RIGHT_CLOSE, 0, 0, 0);
    long client_event = invoke(SYSCALL_CAP_DERIVE, endpoint, client,
        ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE | CAP_RIGHT_CLOSE, 0, 0, 0);
    if (driver_event < 0 || client_event < 0)
        fail(153, child);

    ps2_probe_driver_boot_t driver_boot = {
        .driver = {
            .magic = ONES_PS2_DRIVER_BOOT_MAGIC,
            .data_handle = handles.data_pio,
            .status_handle = handles.status_pio,
            .irq_handle = handles.irq,
            .data_port = 0x60,
            .status_port = 0x64,
            .wait_budget_ns = CHILD_IRQ_WAIT_BUDGET_NS,
        },
        .event_handle = (uint64_t)driver_event,
    };
    launch_plan_t driver_plan = {
        .process = child,
        .image = child_image,
        .image_size = sizeof(child_image),
        .boot = &driver_boot,
        .boot_size = sizeof(driver_boot),
    };
    launch_child(&driver_plan, 160);

    ps2_probe_client_boot_t client_boot = {
        .magic = PS2_PROBE_CLIENT_BOOT_MAGIC,
        .event_handle = (uint64_t)client_event,
        .expected_code = 0x1c,
        .wait_budget_ns = CLIENT_WAIT_BUDGET_NS,
        .reserved = 0,
    };
    launch_plan_t client_plan = {
        .process = client,
        .image = client_image,
        .image_size = sizeof(client_image),
        .boot = &client_boot,
        .boot_size = sizeof(client_boot),
    };
    launch_child(&client_plan, 170);

    /*
     * guest 状态码原样上抛：driver 60/61/62/63/64/65/100+N 见 child.c；
     * client 70 = 一条事件都没有，72 = 只有 press，73 = 只收到别的键。
     */
    uint64_t driver_status = wait_child_exit(child, inspect.process_identity,
        create.audit_cookie, 180);
    if (driver_status != 0)
        fail(driver_status, child);

    /*
     * 驱动已经退出，root 关掉发送侧：客户端必须从通道上看到关闭而正常收尾，
     * 而不是靠自己的 deadline 超时。这是"事件源消失对客户端可见"的证人。
     */
    if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SHUTDOWN, endpoint,
            ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND, 0, 0, 0, 0))
        fail(126, child);
    uint64_t client_status = wait_child_exit(client,
        client_inspect.process_identity, client_create.audit_cookie, 182);
    if (client_status != 0)
        fail(client_status, client);

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CONTROL_REVOKE, handles.control,
               1, 0, 0, 0, 0))
        fail(124, child);
    long now_after = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now_after < 0)
        fail(125, child);
    if (wait_receipt_state(handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_RELEASED,
            (uint64_t)now_after + WAIT_BUDGET_NS) != 0)
        fail(127, child);

    /* 端口已释放：同一个 root 重新 claim 必须成功。 */
    long reclaim_now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (reclaim_now < 0)
        fail(210, child);
    ps2_profile_t reclaim_profile;
    build_profile(&reclaim_profile, spare_inspect.process_identity, &keys,
        RECLAIM_IDENTITY_LOW);
    long reclaim = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_PROPOSE,
        catalog, keyboard_view, spare, (uint64_t)&reclaim_profile,
        sizeof(reclaim_profile), (uint64_t)reclaim_now + PROPOSAL_TTL_NS);
    if (reclaim < 0)
        fail(400 + (uint64_t)(-reclaim), child);
    claim_handles_t reclaim_handles;
    zero_experimental_device_identity_t spare_identity = {
        .low = RECLAIM_IDENTITY_LOW,
        .high = spare_inspect.process_identity ^ REQUEST_IDENTITY_SALT,
    };
    if (parse_proposal((uint64_t)reclaim, spare_identity, &reclaim_handles) != 0)
        fail(212, child);
    long reclaim_commit = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_COMMIT,
        reclaim, 0, 0, 0, 0, 0);
    if (reclaim_commit != 0)
        fail(420 + (uint64_t)(-reclaim_commit), child);
    if (wait_receipt_state(reclaim_handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_COMMITTED,
            (uint64_t)reclaim_now + WAIT_BUDGET_NS) != 0)
        fail(214, child);
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CONTROL_REVOKE,
               reclaim_handles.control, 1, 0, 0, 0, 0))
        fail(215, child);
    if (wait_receipt_state(reclaim_handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_RELEASED,
            (uint64_t)reclaim_now + WAIT_BUDGET_NS) != 0)
        fail(216, child);
    if (invoke(SYSCALL_CAP_CLOSE, reclaim_handles.control, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, reclaim_handles.receipt, 0, 0, 0, 0, 0))
        fail(217, child);

    if (invoke(SYSCALL_CAP_CLOSE, endpoint, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, handles.control, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, handles.receipt, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, keyboard_view, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, catalog, 0, 0, 0, 0, 0))
        fail(128, 0);

    static const char message[] =
        "ones: PNP0303 claimed; driver delivered keyboard events to client\n";
    debug_text(message, sizeof(message) - 1);
    (void)invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
