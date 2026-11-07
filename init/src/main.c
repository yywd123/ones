/*
 * ones root 的最小固件窗口证人：
 *   1. 从 construction bootstrap 找到 FWMW capability；
 *   2. 把 window region 预映射为 root 的只读 VA 视图；
 *   3. 建立 uACPI heap，执行 initialize + namespace_load。
 * 本切片不产生 PCI/IO/IRQ effect，也不把 window 当作 device authority。
 */
#include <stdint.h>
#include <stddef.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/firmware_window.h>
#ifdef ONES_UACPI
#include <uacpi/namespace.h>
#include <uacpi/uacpi.h>

#include "uacpi_osl.h"
#endif

static __attribute__((noreturn)) void success_exit(void)
{
    (void)zero_syscall6(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || bytes < sizeof(zero_experimental_construction_bootstrap_attachment_list_t)
            || zero_experimental_construction_bootstrap_open((const void *)bootstrap,
                (size_t)bytes, &facts, NULL) != 0)
        process_exit(2);

    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find((const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle || !fw->region_count || !fw->rsdp_physical)
        process_exit(3);

#ifdef ONES_UACPI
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
        process_exit(status == UACPI_STATUS_DENIED
            ? 60 + (uint64_t)ones_uacpi_denied_reason()
            : 40 + (uint64_t)status);
    uacpi_namespace_node *root = uacpi_namespace_root();
    uacpi_namespace_node *system_bus = NULL;
    if (!root
            || uacpi_namespace_node_find(root, "\\_SB", &system_bus)
                != UACPI_STATUS_OK
            || !system_bus)
        process_exit(80);
#endif
    success_exit();
}
