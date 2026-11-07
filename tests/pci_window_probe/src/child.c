/*
 * VGA LFB child：消费 claim 安装到它表里的 MMIO cap，映射整段 linear
 * framebuffer 并写入彩色渐变。只依赖公开 device ABI，不假设 Kernel 布局。
 */
#include <stdint.h>

#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e455356474131) /* "ONESVGA1" */

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t mmio_handle;
    uint64_t virtual_address;
    uint64_t length;
} child_bootstrap_t;

static long invoke6(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                    uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = e;
    register uint64_t sixth asm("r9") = f;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth), "r"(sixth)
                 : "rcx", "r11", "memory");
    return (long)number;
}

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused) {
    (void)unused;
    const volatile child_bootstrap_t *boot =
        (const volatile child_bootstrap_t *)boot_va;
    uint64_t status = 40;
    if (!boot || boot->magic != CHILD_BOOT_MAGIC || boot->mmio_handle == 0
            || boot->length < 4096
            || (boot->length & (ZERO_PAGE_SIZE - 1)))
        goto finish;
    zero_experimental_device_mmio_map_request_t request;
    uint8_t *raw = (uint8_t *)&request;
    for (unsigned i = 0; i < sizeof(request); i++) raw[i] = 0;
    request.size = sizeof(request);
    request.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
    request.flags = 0;
    request.resource_offset = 0;
    request.length = boot->length;
    request.target_virtual_address = boot->virtual_address;
    request.request_identity.low = UINT64_C(0x4f4e455356474133);
    request.request_identity.high = UINT64_C(0x1122334455667788);
    request.protections = ZERO_EXPERIMENTAL_DEVICE_MMIO_PROT_READ
        | ZERO_EXPERIMENTAL_DEVICE_MMIO_PROT_WRITE;
    request.mapping_flags = ZERO_EXPERIMENTAL_DEVICE_MMIO_MAP_FIXED_NOREPLACE;
    status = 41;
    long mapping = invoke6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_MMIO_MAP,
                           boot->mmio_handle, (uint64_t)&request, 0, 0, 0, 0);
    if (mapping <= 0) goto finish;
    /*
     * 不依赖具体显示模式：整段 LFB 填成沿内存线性变化的彩虹，任何 pitch
     * 下都会出现连续彩色条带。1024x768x32 只是常见 QEMU GOP 模式。
     */
    volatile uint32_t *fb = (volatile uint32_t *)boot->virtual_address;
    uint64_t pixels = boot->length / 4;
    for (uint64_t i = 0; i < pixels; i++) {
        uint32_t x = (uint32_t)(i % 1024);
        uint32_t y = (uint32_t)((i / 1024) % 768);
        uint32_t r = (x * 255u) / 1023u;
        uint32_t g = (y * 255u) / 767u;
        uint32_t b = (((x >> 5) + (y >> 5)) & 1u) ? 224u : 64u;
        fb[i] = (r << 16) | (g << 8) | b;
    }
    status = 0;
finish:
    invoke6(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}
