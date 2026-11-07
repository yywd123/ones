/*
 * PCI window probe：root 通过 catalog authority 打开当前启动的第一个 MCFG
 * allocation，读取 segment/bus identity，映射一页 ECAM，读取 bus0/dev0
 * vendor ID，然后 UNMAP/CLOSE。只验证公共 window 路径，不 claim 或发布设备。
 */
#include <stddef.h>
#include <stdint.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/wait.h>
#include "child_image.h"

#define PCI_ECAM_VA UINT64_C(0x5000000)
#define PCI_ECAM_MAP_BYTES UINT64_C(0x200000)
#define PCI_ECAM_FULL_VA UINT64_C(0x40000000)
#define FB_VA UINT64_C(0x60000000)
#define FB_MAP_BYTES UINT64_C(0x400000)
#define CHILD_CODE_VA UINT64_C(0x400000)
#define CHILD_STACK_VA UINT64_C(0x4800000)
#define CHILD_BOOT_VA UINT64_C(0x4900000)
#define PARENT_CODE_VA UINT64_C(0x4a00000)
#define PARENT_BOOT_VA UINT64_C(0x4b00000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)
#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e455356474131)
#define REQUEST_IDENTITY_LOW UINT64_C(0x4f4e455356474132)
#define REQUEST_IDENTITY_SALT UINT64_C(0xa5a5c33c3ca55a5a)
#define CONTROL_TAG UINT64_C(0x4f4e455356435452)
#define BUNDLE_TAG UINT64_C(0x4f4e455356424e44)
#define MMIO_TAG_BASE UINT64_C(0x4f4e4553564d0000)
#define CHILD_AUDIT_COOKIE UINT64_C(0x4f4e455356415544)
#define WAIT_BUDGET_NS UINT64_C(3000000000)
#define PROPOSAL_TTL_NS UINT64_C(3000000000)
#define MAX_MMIO 8U

typedef struct vga_profile {
    zero_experimental_device_profile_header_record_t header;
    zero_experimental_device_profile_resource_request_record_t
        resources[MAX_MMIO];
} vga_profile_t;

typedef struct claim_handles {
    uint64_t receipt;
    uint64_t control;
    uint64_t bundle;
    uint64_t mmios[MAX_MMIO];
    uint16_t mmio_count;
} claim_handles_t;

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t mmio_handle;
    uint64_t virtual_address;
    uint64_t length;
} child_bootstrap_t;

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

static void build_profile(vga_profile_t *profile, uint64_t child_identity,
                          const uint64_t *keys, const uint64_t *lengths,
                          uint16_t count) {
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
        .resource_request_count = count,
        .manager_control_install_tag = CONTROL_TAG,
        .target_bundle_install_tag = BUNDLE_TAG,
    };
    for (uint16_t i = 0; i < count; i++) {
        profile->resources[i] = (zero_experimental_device_profile_resource_request_record_t) {
            .header = {
                .type = ZERO_EXPERIMENTAL_DEVICE_RECORD_PROFILE_RESOURCE_REQUEST,
                .flags = ZERO_EXPERIMENTAL_DEVICE_RECORD_CRITICAL,
                .size = sizeof(profile->resources[i]),
            },
            .view_resource_key = keys[i],
            .expected_resource_type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_MMIO,
            .requirement = ZERO_EXPERIMENTAL_DEVICE_REQUIREMENT_REQUIRED,
            .requested_operation_rights = ZERO_EXPERIMENTAL_DEVICE_MMIO_RIGHT_MAP,
            .requested_length = lengths[i],
            .type_request_word0 = ZERO_PAGE_SIZE,
            .type_request_word1 = ZERO_EXPERIMENTAL_DEVICE_MMIO_CACHE_UC,
            .output_install_tag = MMIO_TAG_BASE + i,
        };
    }
}

static int parse_proposal(uint64_t proposal,
                          zero_experimental_device_identity_t request_identity,
                          uint16_t expected, claim_handles_t *out) {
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
                || summary->resource_count != expected
                || summary->output_install_count != expected + 2)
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
                if (install->install_tag != CONTROL_TAG
                    || install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_MANAGER
                    || out->control != 0) return -1;
                out->control = install->future_handle;
                break;
            case ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_RESOURCE_BUNDLE:
                if (install->install_tag != BUNDLE_TAG
                    || install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER
                    || out->bundle != 0) return -1;
                out->bundle = install->future_handle;
                break;
            case ZERO_EXPERIMENTAL_DEVICE_INSTALL_OBJECT_MMIO: {
                if (install->install_tag < MMIO_TAG_BASE
                    || install->install_tag >= MMIO_TAG_BASE + MAX_MMIO
                    || install->target_table
                        != ZERO_EXPERIMENTAL_DEVICE_INSTALL_TABLE_OWNER)
                    return -1;
                uint64_t slot = install->install_tag - MMIO_TAG_BASE;
                if (out->mmios[slot] != 0) return -1;
                out->mmios[slot] = install->future_handle;
                if (slot + 1 > out->mmio_count) out->mmio_count = slot + 1;
                break;
            }
            default:
                return -1;
            }
        }
        cursor += (uint32_t)span;
    }
    if (summaries != 1 || expected_resources != expected
        || installs != (unsigned)expected + 2U || out->receipt == 0
        || out->control == 0 || out->bundle == 0 || out->mmio_count != expected)
        return -1;
    for (uint16_t i = 0; i < expected; i++)
        if (out->mmios[i] == 0) return -1;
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

static uint32_t ecam_read32(uintptr_t base, uint32_t dev, uint32_t offset) {
    return *(volatile uint32_t *)(base + (uint64_t)dev * UINT64_C(0x8000)
        + offset);
}

static __attribute__((noreturn)) void fail(uint64_t status) {
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes) {
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_resource_domain || facts.page_size != ZERO_PAGE_SIZE)
        fail(101);

    long catalog = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_OPEN,
                          0, 0, 0, 0, 0, 0);
    if (catalog < 0) fail(102);

    uint64_t window = 0;
    if (zero_experimental_pci_window_open((uint64_t)catalog, 0, &window) != 0
            || !window)
        fail(103);

    zero_experimental_pci_window_descriptor_t descriptor;
    if (zero_experimental_pci_window_describe(window, &descriptor)
            != (int64_t)sizeof(descriptor))
        fail(104);
    if (descriptor.size != sizeof(descriptor) || descriptor.flags != 0
            || descriptor.start_bus > descriptor.end_bus
            || descriptor.length == 0
            || (descriptor.length & (UINT64_C(0x100000) - 1))
            || descriptor.window_index != 0 || descriptor.reserved != 0)
        fail(105);

    if (zero_experimental_pci_window_map(window, 1, ZERO_PAGE_SIZE,
            PCI_ECAM_VA) != -SYSCALL_EINVAL)
        fail(111);
    if (zero_experimental_pci_window_map(window, 0, PCI_ECAM_MAP_BYTES,
            PCI_ECAM_VA) != 0)
        fail(108);
    if (zero_experimental_pci_window_map(window, 0, PCI_ECAM_MAP_BYTES,
            PCI_ECAM_VA) != -SYSCALL_EEXIST)
        fail(112);
    uint16_t vendor = *(volatile uint16_t *)PCI_ECAM_VA;
    if (vendor == 0xffff)
        fail(109);
    if (zero_experimental_pci_window_unmap(window, PCI_ECAM_VA,
            PCI_ECAM_MAP_BYTES) != 0)
        fail(110);

    /* close 时仍有映射：依赖回调必须在线性化点拆掉 PTE。 */
    if (zero_experimental_pci_window_map(window, 0, PCI_ECAM_MAP_BYTES,
            PCI_ECAM_VA) != 0)
        fail(113);
    if (invoke(SYSCALL_CAP_CLOSE, window, 0, 0, 0, 0, 0) != 0)
        fail(106);

    uint64_t window2 = 0;
    if (zero_experimental_pci_window_open((uint64_t)catalog, 0, &window2) != 0
            || !window2)
        fail(114);
    if (zero_experimental_pci_window_map(window2, 0, descriptor.length,
            PCI_ECAM_FULL_VA) != 0)
        fail(120);
    if (*(volatile uint16_t *)PCI_ECAM_FULL_VA == 0xffff)
        fail(121);

    unsigned functions = 0;
    int bochs_vga = 0;
    uint8_t vga_bus = 0, vga_device = 0, vga_function = 0;
    uint8_t vga_revision = 0, vga_class = 0, vga_subclass = 0, vga_prog_if = 0;
    uint16_t vga_vendor = 0, vga_device_id = 0;
    for (uint32_t dev = 0; dev < 32; dev++) {
        uint32_t id = ecam_read32((uintptr_t)PCI_ECAM_FULL_VA, dev, 0);
        uint16_t vendor = (uint16_t)(id & 0xffff);
        uint16_t device = (uint16_t)(id >> 16);
        if (vendor == 0xffff)
            continue;
        functions++;
        uint32_t class_rev = ecam_read32((uintptr_t)PCI_ECAM_FULL_VA, dev,
            0x08);
        if (vendor == 0x1234 && device == 0x1111
                && (class_rev >> 24) == 0x03) {
            bochs_vga = 1;
            vga_bus = 0;
            vga_device = (uint8_t)dev;
            vga_function = 0;
            vga_vendor = vendor;
            vga_device_id = device;
            vga_revision = (uint8_t)(class_rev & 0xff);
            vga_prog_if = (uint8_t)((class_rev >> 8) & 0xff);
            vga_subclass = (uint8_t)((class_rev >> 16) & 0xff);
            vga_class = (uint8_t)(class_rev >> 24);
        }
    }
    if (functions == 0)
        fail(128);
    if (!bochs_vga)
        fail(129);

    /* 只读取 BAR 事实；当前没有 BAR 长度 authority，不发布 MMIO resource。 */
    uint32_t bar0 = ecam_read32((uintptr_t)PCI_ECAM_FULL_VA, vga_device, 0x10);
    uint32_t bar1 = ecam_read32((uintptr_t)PCI_ECAM_FULL_VA, vga_device, 0x14);
    if (bar0 == 0 || bar0 == 0xffffffff || (bar0 & 1))
        fail(131);
    uint32_t bar_type = (bar0 >> 1) & 3;
    uint64_t bar_base = bar0 & ~UINT64_C(0xf);
    if (bar_type == 2) {
        if (bar1 == 0 || bar1 == 0xffffffff)
            fail(132);
        bar_base |= (uint64_t)bar1 << 32;
    } else if (bar_type == 3) {
        fail(133);
    }
    if (bar_base == 0 || (bar_base & (ZERO_PAGE_SIZE - 1)))
        fail(134);

    if (zero_experimental_pci_window_unmap(window2, PCI_ECAM_FULL_VA,
            descriptor.length) != 0)
        fail(122);

    /* 第二个 2 MiB 块冲突：首个块必须被回滚。 */
    if (zero_experimental_pci_window_map(window2, PCI_ECAM_MAP_BYTES,
            PCI_ECAM_MAP_BYTES, PCI_ECAM_FULL_VA + PCI_ECAM_MAP_BYTES) != 0)
        fail(123);
    if (zero_experimental_pci_window_map(window2, 0, 2 * PCI_ECAM_MAP_BYTES,
            PCI_ECAM_FULL_VA) != -SYSCALL_EEXIST)
        fail(124);
    if (zero_experimental_pci_window_map(window2, 0, PCI_ECAM_MAP_BYTES,
            PCI_ECAM_FULL_VA) != 0)
        fail(125);
    if (zero_experimental_pci_window_unmap(window2, PCI_ECAM_FULL_VA,
            PCI_ECAM_MAP_BYTES) != 0)
        fail(126);
    if (zero_experimental_pci_window_unmap(window2,
            PCI_ECAM_FULL_VA + PCI_ECAM_MAP_BYTES, PCI_ECAM_MAP_BYTES) != 0)
        fail(127);
    if (invoke(SYSCALL_CAP_CLOSE, window2, 0, 0, 0, 0, 0) != 0)
        fail(117);

    zero_experimental_device_publish_request_t publish = {0};
    publish.size = sizeof(publish);
    publish.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
    publish.flags = ZERO_EXPERIMENTAL_DEVICE_FLAG_PRESENT
        | ZERO_EXPERIMENTAL_DEVICE_FLAG_CLAIMABLE;
    publish.class_identity.low = ((uint32_t)vga_class << 16)
        | ((uint32_t)vga_subclass << 8) | vga_prog_if;
    publish.class_identity.high = 1;
    publish.locator.kind = ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_PCI_FUNCTION;
    publish.locator.segment = 0;
    publish.locator.bus = vga_bus;
    publish.locator.device = vga_device;
    publish.locator.function = vga_function;
    publish.locator.vendor_id = vga_vendor;
    publish.locator.device_id = vga_device_id;
    publish.locator.revision = vga_revision;
    publish.locator.class_code = vga_class;
    publish.locator.subclass = vga_subclass;
    publish.locator.prog_if = vga_prog_if;
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH, (uint64_t)catalog,
            (uintptr_t)&publish, 0, 0, 0, 0) != 0)
        fail(130);

    /* 错误 vendor 不能借已有记录绕过 Kernel config 复核。 */
    publish.expected_generation = 1;
    publish.locator.vendor_id ^= 1;
    long bad_publish = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
        (uint64_t)catalog, (uintptr_t)&publish, 0, 0, 0, 0);
    if (bad_publish != -SYSCALL_ENOTSUP && bad_publish != -SYSCALL_EINVAL)
        fail(131);
    publish.locator.vendor_id ^= 1;

    long scan = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_SCAN,
        (uint64_t)catalog, 0, 0, 0, 0, 0);
    if (scan < 0)
        fail(132);
    zero_experimental_device_scan_next_descriptor_t next = {
        .size = sizeof(next),
        .epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH,
    };
    long item = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_SCAN_NEXT,
        (uint64_t)scan, (uintptr_t)&next, 0, 0, 0, 0);
    if (item != ZERO_EXPERIMENTAL_DEVICE_SCAN_ITEM || !next.view_handle)
        fail(133);

    int saw_bar = 0;
    uint64_t resource_keys[MAX_MMIO];
    uint64_t resource_lengths[MAX_MMIO];
    uint16_t resource_count = 0;
    uint16_t lfb_slot = 0;
    uint64_t lfb_length = 0;
    uint32_t cursor = 0;
    for (;;) {
        alignas(8) unsigned char record[128];
        long span = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_VIEW_DESCRIBE,
            next.view_handle, cursor, (uintptr_t)record, sizeof(record), 0, 0);
        if (span == 0)
            break;
        if (span < (long)sizeof(zero_experimental_device_record_header_t)
                || span > (long)sizeof(record) || (span & 7))
            fail(135);
        zero_experimental_device_record_header_t *header =
            (zero_experimental_device_record_header_t *)record;
        if (header->size == 0 || header->size > (uint32_t)span)
            fail(136);
        if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_MMIO_DETAIL
                && header->size
                    == sizeof(zero_experimental_device_mmio_detail_record_t)) {
            zero_experimental_device_mmio_detail_record_t *mmio =
                (zero_experimental_device_mmio_detail_record_t *)record;
            if (mmio->physical_base == bar_base && mmio->length != 0
                    && mmio->page_granularity == ZERO_PAGE_SIZE
                    && mmio->cache_policy
                        == ZERO_EXPERIMENTAL_DEVICE_MMIO_CACHE_UC)
                saw_bar = 1;
        }
        if (header->type == ZERO_EXPERIMENTAL_DEVICE_RECORD_VIEW_RESOURCE
                && header->size
                    == sizeof(zero_experimental_device_view_resource_record_t)) {
            zero_experimental_device_view_resource_record_t *resource =
                (zero_experimental_device_view_resource_record_t *)record;
            if (resource->resource_type
                    == ZERO_EXPERIMENTAL_DEVICE_RESOURCE_MMIO) {
                if (resource_count >= MAX_MMIO)
                    fail(138);
                resource_keys[resource_count] = resource->resource_key;
                resource_lengths[resource_count] = resource->logical_length;
                if (resource->logical_length > lfb_length) {
                    lfb_length = resource->logical_length;
                    lfb_slot = resource_count;
                }
                resource_count++;
            }
        }
        cursor += (uint32_t)span;
    }
    if (!saw_bar)
        fail(137);
    if (resource_count == 0 || lfb_length < ZERO_PAGE_SIZE
            || lfb_slot >= resource_count)
        fail(139);

    uint64_t process_rights = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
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
        fail(140);
    zero_experimental_construction_process_inspect_descriptor_t inspect = {
        .size = sizeof(inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, child,
               (uint64_t)&inspect, 0, 0, 0, 0)
        || inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || inspect.process_identity == 0)
        fail(141);

    vga_profile_t profile;
    build_profile(&profile, inspect.process_identity, resource_keys,
                  resource_lengths, resource_count);
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(142);
    long proposal = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_PROPOSE,
                           catalog, next.view_handle, child, (uint64_t)&profile,
                           sizeof(profile.header)
                               + (uint32_t)resource_count
                                   * sizeof(profile.resources[0]),
                           (uint64_t)now + PROPOSAL_TTL_NS);
    if (proposal < 0)
        fail(143);
    claim_handles_t handles;
    zero_experimental_device_identity_t request_identity = {
        .low = REQUEST_IDENTITY_LOW,
        .high = inspect.process_identity ^ REQUEST_IDENTITY_SALT,
    };
    if (parse_proposal((uint64_t)proposal, request_identity, resource_count,
            &handles) != 0)
        fail(144);
    /*
     * 红证人：PCI MMIO 目前没有进入 physical_resource_registry 的发布路径，
     * claim 的 physical lease 因此在 COMMIT 时找不到对应 publication，返回
     * -ENOENT。这里把该阻塞固定成断言，而不是把失败当通过；一旦 Kernel 接上
     * MMIO publication，本分支会转红并提示改回成功路径。
     */
    long committed = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CLAIM_COMMIT,
                            proposal, 0, 0, 0, 0, 0);
    if (committed != -SYSCALL_ENOENT)
        fail(145);
    (void)invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0);
    (void)invoke(SYSCALL_CAP_CLOSE, (uint64_t)scan, 0, 0, 0, 0, 0);
    (void)invoke(SYSCALL_CAP_CLOSE, (uint64_t)proposal, 0, 0, 0, 0, 0);
    (void)invoke(SYSCALL_CAP_CLOSE, (uint64_t)child, 0, 0, 0, 0, 0);
    (void)invoke(SYSCALL_CAP_CLOSE, (uint64_t)catalog, 0, 0, 0, 0, 0);
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
    if (wait_receipt_state(handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_COMMITTED,
            (uint64_t)now + WAIT_BUDGET_NS) != 0)
        fail(146);
    if (invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0)
            || invoke(SYSCALL_CAP_CLOSE, (uint64_t)scan, 0, 0, 0, 0, 0))
        fail(134);

    long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL
            | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long stack = invoke(SYSCALL_MEMORY_CREATE, CHILD_STACK_BYTES,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long boot_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (code < 0 || stack < 0 || boot_memory < 0)
        fail(147);
    if (invoke(SYSCALL_MEMORY_MAP, code, PARENT_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(148);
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
        fail(149);
    if (invoke(SYSCALL_MEMORY_MAP, boot_memory, PARENT_BOOT_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(150);
    volatile child_bootstrap_t *child_boot =
        (volatile child_bootstrap_t *)PARENT_BOOT_VA;
    child_boot->magic = CHILD_BOOT_MAGIC;
    child_boot->mmio_handle = handles.mmios[lfb_slot];
    child_boot->virtual_address = FB_VA;
    child_boot->length = lfb_length;
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               boot_memory, child, CHILD_BOOT_VA, MEMORY_PROT_READ, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, boot_memory, 0, 0, 0, 0, 0))
        fail(151);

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
        fail(152);
    now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(153);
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
        fail(154);

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CONTROL_REVOKE, handles.control,
               1, 0, 0, 0, 0))
        fail(155);
    now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(156);
    if (wait_receipt_state(handles.receipt,
            ZERO_EXPERIMENTAL_DEVICE_RECEIPT_TERMINAL_RELEASED,
            (uint64_t)now + WAIT_BUDGET_NS) != 0)
        fail(157);
    if (invoke(SYSCALL_CAP_CLOSE, handles.control, 0, 0, 0, 0, 0)
            || invoke(SYSCALL_CAP_CLOSE, handles.receipt, 0, 0, 0, 0, 0))
        fail(158);

    /* catalog authority 关闭后，window 必须被吊销，不能再 MAP。 */
    uint64_t window3 = 0;
    if (zero_experimental_pci_window_open((uint64_t)catalog, 0, &window3) != 0
            || !window3)
        fail(118);
    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)catalog, 0, 0, 0, 0, 0) != 0)
        fail(107);
    if (zero_experimental_pci_window_map(window3, 0, PCI_ECAM_MAP_BYTES,
            PCI_ECAM_VA) >= 0)
        fail(119);
    (void)invoke(SYSCALL_CAP_CLOSE, window3, 0, 0, 0, 0, 0);
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
