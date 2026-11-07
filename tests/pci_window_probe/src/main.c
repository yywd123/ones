/*
 * PCI window probe：root 通过 catalog authority 打开当前启动的第一个 MCFG
 * allocation，并读取 segment/bus identity。当前切片不映射 ECAM，因此不读
 * config space；只验证 OPEN/DESCRIBE 的公共路径和 authority 边界。
 */
#include <stddef.h>
#include <stdint.h>

#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/pci_window.h>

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

    if (invoke(SYSCALL_CAP_CLOSE, window, 0, 0, 0, 0, 0) != 0)
        fail(106);
    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)catalog, 0, 0, 0, 0, 0) != 0)
        fail(107);
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
