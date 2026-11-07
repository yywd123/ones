/*
 * ones 的最小 freestanding uACPI OSL。
 *
 * 表访问只落在 Kernel 交付的 firmware window region 上；这里没有 raw
 * physical map、PCI/IO/IRQ callback，也没有第二套表目录。
 */
#include "uacpi_osl.h"

#include <stddef.h>
#include <stdint.h>

#include <uacpi/kernel_api.h>

#include <zero/abi.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/memory_object.h>
#include <zero/runtime.h>

#define WINDOW_MAX_REGIONS 16U
#define WINDOW_VA_BASE UINT64_C(0x60000000)
#define WINDOW_VA_LIMIT UINT64_C(0x70000000)
#define UACPI_HEAP_VA UINT64_C(0x78000000)
#define UACPI_HEAP_BYTES (8U * 1024U * 1024U)

typedef struct ones_window_region {
    uint64_t physical;
    uint64_t bytes;
    uintptr_t va;
} ones_window_region_t;

static ones_window_region_t g_regions[WINDOW_MAX_REGIONS];
static uint32_t g_region_count;
static uint64_t g_rsdp_physical;

static uint32_t g_denied_reason;
static uint8_t *g_heap;
static size_t g_heap_used;
static size_t g_heap_size;

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

int ones_firmware_window_configure(uint64_t window_handle,
        uint32_t region_count, uint64_t rsdp_physical)
{
    if (!window_handle || !region_count || region_count > WINDOW_MAX_REGIONS
            || !rsdp_physical)
        return -1;
    uintptr_t va = (uintptr_t)WINDOW_VA_BASE;
    for (uint32_t index = 0; index < region_count; index++) {
        zero_experimental_firmware_window_region_record_t record;
        if (zero_experimental_firmware_window_describe(window_handle, index,
                &record) != (int64_t)sizeof(record))
            return -1;
        if (!record.bytes || (record.bytes & (UINT64_C(4096) - 1)))
            return -1;
        if (va > WINDOW_VA_LIMIT || record.bytes > WINDOW_VA_LIMIT - va)
            return -1;
        if (zero_experimental_firmware_window_map(window_handle, index, 0,
                record.bytes, va) != 0)
            return -1;
        g_regions[index] = (ones_window_region_t) {
            .physical = record.physical_start,
            .bytes = record.bytes,
            .va = va,
        };
        va += record.bytes;
    }
    g_region_count = region_count;
    g_rsdp_physical = rsdp_physical;
    return 0;
}

uint32_t ones_uacpi_denied_reason(void)
{
    return g_denied_reason;
}

int ones_uacpi_heap_init(void)
{
    int64_t memory = zero_memory_create(UACPI_HEAP_BYTES,
        CAP_RIGHT_MEMORY_ALL, 0);
    if (memory < 0)
        return -1;
    if (zero_memory_map((uint64_t)memory, (uintptr_t)UACPI_HEAP_VA,
            MEMORY_PROT_READ | MEMORY_PROT_WRITE) != 0)
        return -1;
    g_heap = (uint8_t *)(uintptr_t)UACPI_HEAP_VA;
    g_heap_used = 0;
    g_heap_size = UACPI_HEAP_BYTES;
    return 0;
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address)
{
    if (!out_rsdp_address || !g_rsdp_physical)
        return UACPI_STATUS_NOT_FOUND;
    *out_rsdp_address = (uacpi_phys_addr)g_rsdp_physical;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len)
{
    uint64_t end;
    if (!len || __builtin_add_overflow((uint64_t)addr, (uint64_t)len, &end))
        return UACPI_MAP_FAILED;
    for (uint32_t index = 0; index < g_region_count; index++) {
        const ones_window_region_t *region = &g_regions[index];
        uint64_t region_end;
        if (__builtin_add_overflow(region->physical, region->bytes,
                &region_end))
            return UACPI_MAP_FAILED;
        if ((uint64_t)addr < region->physical || end > region_end)
            continue;
        return (void *)(region->va + ((uint64_t)addr - region->physical));
    }
    return UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *addr, uacpi_size len)
{
    (void)addr;
    (void)len;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *text)
{
    (void)level;
    (void)text;
}

void *uacpi_kernel_alloc(uacpi_size size)
{
    size_t aligned = (size_t)align_up((uint64_t)size, 16);
    if (!g_heap || aligned > g_heap_size - g_heap_used)
        return NULL;
    void *result = g_heap + g_heap_used;
    g_heap_used += aligned;
    return result;
}

void uacpi_kernel_free(void *ptr)
{
    (void)ptr;
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    int64_t now = zero_syscall6(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    return now > 0 ? (uacpi_u64)now : 0;
}

void uacpi_kernel_stall(uacpi_u8 usec)
{
    (void)usec;
}

void uacpi_kernel_sleep(uacpi_u64 msec)
{
    (void)msec;
}

uacpi_handle uacpi_kernel_create_mutex(void)
{
    return (uacpi_handle)(uintptr_t)1;
}

void uacpi_kernel_free_mutex(uacpi_handle handle)
{
    (void)handle;
}

uacpi_status uacpi_kernel_acquire_mutex(uacpi_handle handle, uacpi_u16 timeout)
{
    (void)handle;
    (void)timeout;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_release_mutex(uacpi_handle handle)
{
    (void)handle;
}

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    return (uacpi_handle)(uintptr_t)1;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle)
{
    (void)handle;
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle)
{
    (void)handle;
    return 0;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags)
{
    (void)handle;
    (void)flags;
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)
{
    return 0;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state)
{
    (void)state;
}

uacpi_thread_id uacpi_kernel_get_thread_id(void)
{
    return (uacpi_thread_id)1;
}

uacpi_handle uacpi_kernel_create_event(void)
{
    return (uacpi_handle)(uintptr_t)1;
}

void uacpi_kernel_free_event(uacpi_handle handle)
{
    (void)handle;
}

uacpi_bool uacpi_kernel_wait_for_event(uacpi_handle handle, uacpi_u16 timeout)
{
    (void)handle;
    (void)timeout;
    return UACPI_FALSE;
}

void uacpi_kernel_signal_event(uacpi_handle handle)
{
    (void)handle;
}

void uacpi_kernel_reset_event(uacpi_handle handle)
{
    (void)handle;
}

#define DENY(code) (g_denied_reason = (code), UACPI_STATUS_DENIED)

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address,
        uacpi_handle *out_handle)
{
    (void)address;
    (void)out_handle;
    /* 没有 PCI config authority；open 只返回 scope token，读永远 0xFF。 */
    if (out_handle) *out_handle = (uacpi_handle)(uintptr_t)1;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle)
{
    (void)handle;
}

#define PCI_READ(bits) \
uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle handle, uacpi_size offset, \
        uacpi_u##bits *value) \
{ \
    (void)handle; (void)offset; *value = 0xff; return UACPI_STATUS_OK; \
}
#define PCI_WRITE(bits) \
uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle handle, uacpi_size offset, \
        uacpi_u##bits value) \
{ \
    (void)handle; (void)offset; (void)value; return UACPI_STATUS_OK; \
}
PCI_READ(8) PCI_READ(16) PCI_READ(32)
PCI_WRITE(8) PCI_WRITE(16) PCI_WRITE(32)

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len,
        uacpi_handle *out_handle)
{
    (void)base;
    (void)len;
    /* 只返回 scope token；实际 IO read/write 仍拒绝。 */
    if (out_handle) *out_handle = (uacpi_handle)(uintptr_t)1;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle)
{
    (void)handle;
}

#define IO_READ(bits) \
uacpi_status uacpi_kernel_io_read##bits(uacpi_handle handle, uacpi_size offset, \
        uacpi_u##bits *value) \
{ \
    (void)handle; (void)offset; *value = 0xff; return UACPI_STATUS_OK; \
}
#define IO_WRITE(bits) \
uacpi_status uacpi_kernel_io_write##bits(uacpi_handle handle, uacpi_size offset, \
        uacpi_u##bits value) \
{ \
    (void)handle; (void)offset; (void)value; return UACPI_STATUS_OK; \
}
IO_READ(8) IO_READ(16) IO_READ(32)
IO_WRITE(8) IO_WRITE(16) IO_WRITE(32)

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *request)
{
    (void)request;
    return DENY(5);
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq,
        uacpi_interrupt_handler handler, uacpi_handle context,
        uacpi_handle *out_handle)
{
    (void)irq;
    (void)handler;
    (void)context;
    /* 只登记软件 handler；没有 Kernel IRQ、unmask 或事件投递。 */
    if (out_handle) *out_handle = (uacpi_handle)(uintptr_t)1;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(
        uacpi_interrupt_handler handler, uacpi_handle handle)
{
    (void)handler;
    (void)handle;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_schedule_work(uacpi_work_type type,
        uacpi_work_handler handler, uacpi_handle context)
{
    (void)type;
    (void)handler;
    (void)context;
    return DENY(8);
}

uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    return UACPI_STATUS_OK;
}
