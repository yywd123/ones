/*
 * ones root 的最小固件窗口证人：
 *   1. 从 construction bootstrap 找到 FWMW capability；
 *   2. 用 FWMW 携带的 RSDP 物理地址定位 window region；
 *   3. 只映射该 region 的 RSDP 页，校验 v1 checksum 后 unmap。
 * 本切片不启动 uACPI，也不把 window 当作 device authority。
 */
#include <stdint.h>
#include <stddef.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/firmware_window.h>

#define PROBE_VA UINT64_C(0x70000000)

static __attribute__((noreturn)) void success_exit(void)
{
    (void)zero_syscall6(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}

static int bytes_equal(const unsigned char *a, const char *b, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (a[i] != (unsigned char)b[i])
            return 0;
    return 1;
}

static int rsdp_v1_valid(const unsigned char *page)
{
    if (!bytes_equal(page, "RSD PTR ", 8))
        return 0;
    unsigned sum = 0;
    for (size_t i = 0; i < 20; i++)
        sum += page[i];
    return (sum & 0xffU) == 0;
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

    for (uint32_t region_index = 0; region_index < fw->region_count; region_index++) {
        zero_experimental_firmware_window_region_record_t record;
        if (zero_experimental_firmware_window_describe(fw->handle, region_index,
                &record) != (int64_t)sizeof(record))
            process_exit(4);
        if (record.size != sizeof(record) || !record.bytes)
            process_exit(4);
        uint64_t end;
        if (__builtin_add_overflow(record.physical_start, record.bytes, &end))
            process_exit(4);
        if (fw->rsdp_physical < record.physical_start || fw->rsdp_physical >= end)
            continue;
        uint64_t offset = fw->rsdp_physical - record.physical_start;
        offset &= ~(UINT64_C(4096) - 1);
        if (offset >= record.bytes)
            process_exit(4);
        int64_t map_result = zero_experimental_firmware_window_map(fw->handle,
            region_index, offset, UINT64_C(4096), PROBE_VA);
        if (map_result != 0)
            process_exit(100 + (uint64_t)(-map_result));
        int found = rsdp_v1_valid((const unsigned char *)PROBE_VA);
        int64_t unmap_result = zero_experimental_firmware_window_unmap(fw->handle,
            PROBE_VA, UINT64_C(4096));
        if (unmap_result != 0)
            process_exit(200 + (uint64_t)(-unmap_result));
        if (found)
            success_exit();
        process_exit(6);
    }
    process_exit(5);
}
