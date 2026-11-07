/*
 * PCI window probe：root 通过 catalog authority 打开当前启动的第一个 MCFG
 * allocation，读取 segment/bus identity，映射一页 ECAM，读取 bus0/dev0
 * vendor ID，然后 UNMAP/CLOSE。只验证公共 window 路径，不 claim 或发布设备。
 */
#include <stddef.h>
#include <stdint.h>

#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/pci_window.h>

#define PCI_ECAM_VA UINT64_C(0x5000000)
#define PCI_ECAM_MAP_BYTES UINT64_C(0x200000)
#define PCI_ECAM_FULL_VA UINT64_C(0x40000000)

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
    publish.flags = ZERO_EXPERIMENTAL_DEVICE_FLAG_PRESENT;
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
        cursor += (uint32_t)span;
    }
    if (!saw_bar)
        fail(137);

    if (invoke(SYSCALL_CAP_CLOSE, next.view_handle, 0, 0, 0, 0, 0)
            || invoke(SYSCALL_CAP_CLOSE, (uint64_t)scan, 0, 0, 0, 0, 0))
        fail(134);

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
