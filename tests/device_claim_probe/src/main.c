/*
 * COM2 claim 切片：ones root 用公开 catalog/view/claim ABI 为一个 INERT child
 * 认领 COM2，child 消费安装到它表里的 PIO cap 并写一个字节。
 * 不新增 Kernel 私有入口；失败以具体 process-exit 断言暴露。
 */
#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/wait.h>
#include "child_image.h"
#include "firmware_discovery.h"

#define COM2_BASE UINT64_C(0x2f8)
#define COM2_LENGTH UINT64_C(8)
#define COM2_BYTE UINT64_C(0x47) /* 'G' */

#define CHILD_CODE_VA UINT64_C(0x400000)
#define CHILD_STACK_VA UINT64_C(0x4800000)
#define CHILD_BOOT_VA UINT64_C(0x4900000)
#define PARENT_CODE_VA UINT64_C(0x4a00000)
#define PARENT_BOOT_VA UINT64_C(0x4b00000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e4553434c4131) /* "ONESCLA1" */
#define REQUEST_IDENTITY_LOW UINT64_C(0x4f4e4553434c4132)
#define REQUEST_IDENTITY_SALT UINT64_C(0xc33ca55a5aa5c33c)
#define MANAGER_CONTROL_TAG UINT64_C(0x4f4e4553434f4e54)
#define TARGET_BUNDLE_TAG UINT64_C(0x4f4e455342554e44)
#define PIO_INSTALL_TAG UINT64_C(0x4f4e455350494f31)
#define IRQ_INSTALL_TAG UINT64_C(0x4f4e455349525133)
#define CHILD_AUDIT_COOKIE UINT64_C(0x4f4e4553434c4133)
#define WAIT_BUDGET_NS UINT64_C(3000000000)
#define PROPOSAL_TTL_NS UINT64_C(3000000000)

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t pio_handle;
    uint64_t byte;
    uint64_t reserved;
} child_bootstrap_t;

typedef struct com2_profile {
    zero_experimental_device_profile_header_record_t header;
    zero_experimental_device_profile_resource_request_record_t resources[2];
} com2_profile_t;

typedef struct claim_handles {
    uint64_t receipt;
    uint64_t control;
    uint64_t bundle;
    uint64_t pio;
    uint64_t irq;
} claim_handles_t;

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = e;
    register uint64_t sixth asm("r9") = f;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth), "r"(sixth)
                 : "rcx", "r11", "memory");
    return (long)number;
}

static void zero_bytes(void *pointer, uint64_t bytes) {
    volatile unsigned char *out = (volatile unsigned char *)pointer;
    while (bytes--) *out++ = 0;
}

static __attribute__((noreturn)) void fail(uint64_t status, long child) {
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
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

/* 预期拒绝后的固定红例状态由 fail() 直接写 process-exit。 */

/*
 * 返回 1：该 view 是 COM2，并给出 PIO/IRQ resource key。
 * 返回 0：不是 COM2。
 * 返回 -1：记录 framing 或 COM2 自身不变量不成立。
 */
static int inspect_view(uint64_t view, uint64_t *out_pio, uint64_t *out_irq) {
    uint32_t cursor = 0;
    unsigned summaries = 0;
    unsigned locators = 0;
    unsigned pio_resources = 0;
    unsigned irq_resources = 0;
    unsigned pio_details = 0;
    uint16_t locator_kind = 0;
    uint64_t locator_hid = 0;
    uint32_t locator_uid = 0;
    uint64_t pio_key = 0;
    uint64_t irq_key = 0;
    uint64_t pio_detail_key = 0;
    for (;;) {
        alignas(8) unsigned char record[128];
        long span = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_VIEW_DESCRIBE,
                           view, cursor, (uint64_t)record, sizeof(record), 0, 0);
        if (span == 0) break;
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
        } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_VIEW_RESOURCE) {
            if (header->size
                    != sizeof(zero_experimental_device_view_resource_record_t))
                return -1;
            zero_experimental_device_view_resource_record_t *resource =
                (zero_experimental_device_view_resource_record_t *)record;
            if (resource->resource_type == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO) {
                if (++pio_resources != 1 || resource->logical_length != COM2_LENGTH)
                    return -1;
                pio_key = resource->resource_key;
            } else if (resource->resource_type
                    == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ) {
                if (++irq_resources != 1 || resource->logical_length != 1)
                    return -1;
                irq_key = resource->resource_key;
            }
        } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_DEVICE_LOCATOR) {
            if (++locators != 1
                || header->size != sizeof(zero_experimental_device_locator_record_t))
                return -1;
            zero_experimental_device_locator_record_t *locator =
                (zero_experimental_device_locator_record_t *)record;
            locator_kind = locator->kind;
            locator_hid = locator->firmware_hid;
            locator_uid = locator->firmware_uid;
            /* 固件身份的设备只能由 provider 担保，Kernel 读不了 _CRS。 */
            if (locator->kind
                    == ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE
                && locator->evidence
                    != ZERO_EXPERIMENTAL_DEVICE_LOCATOR_EVIDENCE_PROVIDER_ATTESTED)
                return -1;
        } else if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_PIO_DETAIL) {
            if (header->size != sizeof(zero_experimental_device_pio_detail_record_t))
                return -1;
            zero_experimental_device_pio_detail_record_t *detail =
                (zero_experimental_device_pio_detail_record_t *)record;
            if (detail->base == COM2_BASE && detail->length == COM2_LENGTH) {
                if (++pio_details != 1) return -1;
                pio_detail_key = detail->resource_key;
            }
        }
        cursor += (uint32_t)span;
    }
    if (summaries != 1 || locators != 1) return -1;
    int com2 = locator_kind
            == ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE
        && locator_hid == ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_HID(
            'P', 'N', 'P', '0', '5', '0', '1', 0)
        && locator_uid == 2;
    if (!com2) return 0;
    if (pio_resources != 1 || irq_resources != 1 || pio_details != 1
        || pio_detail_key != pio_key)
        return -1;
    *out_pio = pio_key;
    *out_irq = irq_key;
    return 1;
}

static void build_profile(com2_profile_t *profile, uint64_t child_identity,
                          uint64_t pio_key, uint64_t irq_key) {
    zero_bytes(profile, sizeof(*profile));
    profile->header = (zero_experimental_device_profile_header_record_t) {
        .header = {
            .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_HEADER,
            .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
            .size = sizeof(profile->header),
        },
        .request_identity = {
            .low = REQUEST_IDENTITY_LOW,
            .high = child_identity ^ REQUEST_IDENTITY_SALT,
        },
        .resource_request_count = 2,
        .manager_control_install_tag = MANAGER_CONTROL_TAG,
        .target_bundle_install_tag = TARGET_BUNDLE_TAG,
    };
    zero_experimental_device_profile_resource_request_record_t pio = {
        .header = {
            .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_RESOURCE_REQUEST,
            .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
            .size = sizeof(pio),
        },
        .view_resource_key = pio_key,
        .expected_resource_type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO,
        .requirement = ZERO_EXPERIMENTAL_DEVICE_REQUIREMENT_REQUIRED,
        .requested_operation_rights = ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK,
        .requested_length = COM2_LENGTH,
        .type_request_word0 = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_8,
        .output_install_tag = PIO_INSTALL_TAG,
    };
    zero_experimental_device_profile_resource_request_record_t irq = {
        .header = {
            .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_RESOURCE_REQUEST,
            .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
            .size = sizeof(irq),
        },
        .view_resource_key = irq_key,
        .expected_resource_type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ,
        .requirement = ZERO_EXPERIMENTAL_DEVICE_REQUIREMENT_REQUIRED,
        .requested_operation_rights = ZERO_EXPERIMENTAL_DEVICE_IRQ_RIGHT_MASK,
        .requested_length = 1,
        .type_request_word0 = ZERO_EXPERIMENTAL_DEVICE_IRQ_POLICY_LEVEL_SERVICE,
        .output_install_tag = IRQ_INSTALL_TAG,
    };
    if (pio_key < irq_key) {
        profile->resources[0] = pio;
        profile->resources[1] = irq;
    } else {
        profile->resources[0] = irq;
        profile->resources[1] = pio;
    }
}

static int parse_proposal(uint64_t proposal,
                          zero_experimental_device_identity_t request_identity,
                          claim_handles_t *out) {
    uint32_t cursor = 0;
    unsigned summaries = 0;
    unsigned installs = 0;
    uint16_t expected_resources = 0;
    zero_bytes(out, sizeof(*out));
    for (;;) {
        alignas(8) unsigned char record[128];
        long span = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PROPOSAL_DESCRIBE,
                           proposal, cursor, (uint64_t)record, sizeof(record), 0, 0);
        if (span == 0) break;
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
                || summary->resource_count != 2
                || summary->output_install_count != 4)
                return -1;
            expected_resources = summary->resource_count;
            out->receipt = summary->receipt_handle;
        } else if (header->type
                == ZERO_EXPERIMENTAL_DEVICE_RECORD_PROPOSAL_INSTALL) {
            if (header->size
                    != sizeof(zero_experimental_device_proposal_install_record_t))
                return -1;
            zero_experimental_device_proposal_install_record_t *install =
                (zero_experimental_device_proposal_install_record_t *)record;
            if (install->future_handle == 0) return -1;
            ++installs;
            switch (install->object_kind) {
            case ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_CLAIM_CONTROL:
                if (install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_MANAGER
                    || out->control != 0) return -1;
                out->control = install->future_handle;
                break;
            case ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_RESOURCE_BUNDLE:
                if (install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || out->bundle != 0) return -1;
                out->bundle = install->future_handle;
                break;
            case ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_PIO:
                if (install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || out->pio != 0) return -1;
                out->pio = install->future_handle;
                break;
            case ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_IRQ:
                if (install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || out->irq != 0) return -1;
                out->irq = install->future_handle;
                break;
            }
        }
        cursor += (uint32_t)span;
    }
    if (summaries != 1 || expected_resources != 2 || installs != 4
        || out->receipt == 0 || out->control == 0 || out->bundle == 0
        || out->pio == 0 || out->irq == 0)
        return -1;
    return 0;
}

static int read_receipt(uint64_t receipt,
                        zero_experimental_device_receipt_status_record_t *status) {
    long bytes = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_RECEIPT_STATE_READ,
                        receipt, (uint64_t)status, sizeof(*status), 0, 0, 0);
    if (bytes != (long)sizeof(*status)
        || status->header.type != ZERO_EXPERIMENTAL_DEVICE_RECORD_RECEIPT_STATUS
        || status->header.size != sizeof(*status))
        return -1;
    return 0;
}

static int wait_receipt_state(uint64_t receipt, uint32_t expected,
                              uint64_t deadline) {
    for (;;) {
        zero_experimental_device_receipt_status_record_t status;
        if (read_receipt(receipt, &status) != 0) return -1;
        if (status.state == expected) return 0;
        if (status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_ABORTED
            || status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_QUARANTINED
            || status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_REMOVED
            || status.state == ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_RELEASED)
            return -1;
        long ret = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_RECEIPT_STATE_WAIT,
                          receipt, status.state_sequence, deadline, 0, 0, 0);
        if (ret == -SYSCALL_EAGAIN) continue;
        if (ret != 0) return -1;
    }
}

static void publish_com2(uint64_t catalog, uint64_t io_base,
        uint64_t io_length, uint64_t irq) {
    zero_experimental_device_publish_request_t request;
    __builtin_memset(&request, 0, sizeof(request));
    request.size = sizeof(request);
    request.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
    request.flags = ZERO_EXPERIMENTAL_DEVICE_FLAG_PRESENT
        | ZERO_EXPERIMENTAL_DEVICE_FLAG_CLAIMABLE;
    request.class_identity.low
        = ZERO_EXPERIMENTAL_DEVICE_CLASS_LEGACY_UART_16550_LOW;
    request.class_identity.high
        = ZERO_EXPERIMENTAL_DEVICE_CLASS_LEGACY_UART_16550_HIGH;
    request.locator.kind
        = ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE;
    request.locator.firmware_hid = ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_HID(
        'P', 'N', 'P', '0', '5', '0', '1', 0);
    request.locator.firmware_uid = 2;
    request.locator.firmware_flags
        = ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_FLAG_UID_DECLARED;
    request.property_count = 1;
    request.properties[0].namespace_id
        = ZERO_EXPERIMENTAL_DEVICE_PROPERTY_NAMESPACE_PLATFORM;
    request.properties[0].key
        = ZERO_EXPERIMENTAL_DEVICE_PROPERTY_PLATFORM_INSTANCE;
    request.properties[0].value
        = ZERO_EXPERIMENTAL_DEVICE_PLATFORM_INSTANCE_COM2;
    request.resource_count = 2;
    request.resources[0].key = 11;
    request.resources[0].length = io_length;
    request.resources[0].operation_rights
        = ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK;
    request.resources[0].minimum_granularity = 1;
    request.resources[0].policy0 = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_MASK;
    request.resources[0].type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO;
    request.resources[0].detail0 = io_base;
    request.resources[0].detail1 = io_length;
    request.resources[0].detail2 = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_MASK;
    request.resources[1].key = 12;
    request.resources[1].length = 1;
    request.resources[1].operation_rights
        = ZERO_EXPERIMENTAL_DEVICE_IRQ_RIGHT_MASK;
    request.resources[1].minimum_granularity = 1;
    request.resources[1].policy0
        = ZERO_EXPERIMENTAL_DEVICE_IRQ_POLICY_LEVEL_SERVICE;
    request.resources[1].type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_IRQ;
    request.resources[1].detail0 = ZERO_EXPERIMENTAL_DEVICE_IRQ_ROUTE_GSI;
    request.resources[1].detail1 = irq;
    request.resources[1].detail2 = ZERO_EXPERIMENTAL_DEVICE_IRQ_TRIGGER_LEVEL;
    request.resources[1].detail3 = ZERO_EXPERIMENTAL_DEVICE_IRQ_POLARITY_HIGH;
    long publish = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH, catalog,
                          (uint64_t)&request, 0, 0, 0, 0);
    if (publish != 0)
        fail(140 + (uint64_t)(-publish), 0);
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes) {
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
        fail(128, 0);
    ones_com2_discovery_t discovered;
    if (ones_firmware_discover_com2(fw->handle, fw->region_count,
            fw->rsdp_physical, &discovered) != 0)
        fail(129, 0);
    if (discovered.io_base != COM2_BASE
            || discovered.io_length != COM2_LENGTH || discovered.irq != 3)
        fail(131, 0);

    long catalog = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_OPEN,
                          0, 0, 0, 0, 0, 0);
    if (catalog < 0) fail(102, 0);
    publish_com2((uint64_t)catalog, discovered.io_base, discovered.io_length,
                 discovered.irq);
    long scan = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_SCAN,
                       catalog, 0, 0, 0, 0, 0);
    if (scan < 0) fail(103, 0);
    uint64_t com2_view = 0;
    uint64_t pio_key = 0;
    uint64_t irq_key = 0;
    for (;;) {
        zero_experimental_device_scan_next_descriptor_t next = {
            .size = sizeof(next),
            .epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH,
        };
        long item = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_SCAN_NEXT, scan,
                           (uint64_t)&next, 0, 0, 0, 0);
        if (item == ZERO_EXPERIMENTAL_DEVICE_SCAN_END) break;
        if (item != ZERO_EXPERIMENTAL_DEVICE_SCAN_ITEM || next.view_handle == 0)
            fail(104, 0);
        int kind = inspect_view(next.view_handle, &pio_key, &irq_key);
        if (kind < 0) fail(105, 0);
        if (kind == 0) {
            if (invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0))
                fail(106, 0);
            continue;
        }
        if (com2_view != 0) fail(107, 0);
        com2_view = next.view_handle;
        break;
    }
    if (invoke(SYSCALL_CAP_CLOSE, scan, 0, 0, 0, 0, 0) || com2_view == 0)
        fail(108, 0);

    uint64_t process_rights = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE
        | CAP_RIGHT_CLOSE;
#ifdef ONES_BAD_RIGHTS
    process_rights &= ~ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY;
#endif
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
    if (child < 0) fail(109, 0);
    zero_experimental_construction_process_inspect_descriptor_t inspect = {
        .size = sizeof(inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, child,
               (uint64_t)&inspect, 0, 0, 0, 0)
        || inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || inspect.process_identity == 0)
        fail(110, child);

    uint64_t profile_pio = pio_key;
#ifdef ONES_BAD_EXPECTATION
    profile_pio ^= 1;
#endif
    com2_profile_t profile;
    build_profile(&profile, inspect.process_identity, profile_pio, irq_key);
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) fail(111, child);
    uint64_t proposal_deadline = (uint64_t)now + PROPOSAL_TTL_NS;
    long proposal = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_PROPOSE,
                           catalog, com2_view, child, (uint64_t)&profile,
                           sizeof(profile), proposal_deadline);
#ifdef ONES_BAD_RIGHTS
    if (proposal >= 0) fail(131, child);
    if (proposal != -SYSCALL_EPERM) fail((uint64_t)(-proposal), child);
    fail(201, child); /* 预期 EPERM 已命中；用固定红例状态留证 */
#elif defined(ONES_BAD_EXPECTATION)
    if (proposal >= 0) fail(132, child);
    if (proposal != -SYSCALL_EINVAL) fail((uint64_t)(-proposal), child);
    fail(202, child); /* 预期 EINVAL 已命中；用固定红例状态留证 */
#else
    if (proposal < 0) fail(112, child);
#endif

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

    long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL
            | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long stack = invoke(SYSCALL_MEMORY_CREATE, CHILD_STACK_BYTES,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long boot_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (code < 0 || stack < 0 || boot_memory < 0) fail(116, child);

    if (invoke(SYSCALL_MEMORY_MAP, code, PARENT_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(117, child);
    for (unsigned i = 0; i < sizeof(child_image); ++i)
        ((volatile unsigned char *)PARENT_CODE_VA)[i] = child_image[i];
    if (invoke(SYSCALL_MEMORY_PROTECT, code, MEMORY_PROT_READ, 0, 0, 0, 0)
        || invoke(SYSCALL_MEMORY_SEAL, code, 0, ZERO_PAGE_SIZE,
               MEMORY_SEAL_EXEC_FINAL | MEMORY_SEAL_NO_WRITE, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               code, child, CHILD_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_EXEC, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, code, 0, 0, 0, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               stack, child, CHILD_STACK_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(118, child);

    if (invoke(SYSCALL_MEMORY_MAP, boot_memory, PARENT_BOOT_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(119, child);
    volatile child_bootstrap_t *child_boot =
        (volatile child_bootstrap_t *)PARENT_BOOT_VA;
    child_boot->magic = CHILD_BOOT_MAGIC;
    child_boot->pio_handle = handles.pio;
    child_boot->byte = COM2_BYTE;
    child_boot->reserved = 0;
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               boot_memory, child, CHILD_BOOT_VA, MEMORY_PROT_READ, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, boot_memory, 0, 0, 0, 0, 0))
        fail(120, child);

    zero_experimental_construction_thread_create_request_t thread_request = {
        .size = sizeof(thread_request),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .process = (uint64_t)child,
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
        fail(121, child);
    now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) fail(122, child);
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
        || wait.exit_record.process_identity != inspect.process_identity
        || wait.exit_record.audit_cookie != create.audit_cookie
        || wait.exit_record.status != 0)
        fail(123, child);

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CONTROL_REVOKE, handles.control,
               1, 0, 0, 0, 0))
        fail(124, child);
    now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) fail(125, child);
    if (wait_receipt_state(handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_RELEASED,
            (uint64_t)now + WAIT_BUDGET_NS) != 0)
        fail(126, child);

    if (invoke(SYSCALL_CAP_CLOSE, handles.control, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, handles.receipt, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, com2_view, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, catalog, 0, 0, 0, 0, 0))
        fail(127, 0);
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
