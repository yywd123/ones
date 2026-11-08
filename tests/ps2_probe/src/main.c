/*
 * ones PS/2 discovery probe：用 guest uACPI 从真实 namespace 发现 PNP0303。
 * 只读 _HID/_CRS，不访问 IO，不发布设备，不 claim。
 */
#include <stdint.h>
#include <stddef.h>

#include <zero/experimental/construction.h>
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

    debug_text("ones: PNP0303 PS/2 io=0x60,0x64 irq=1 edge/high\n", 47);
    (void)zero_syscall6(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
