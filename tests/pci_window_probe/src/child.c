/*
 * VGA LFB child：消费 claim 安装到它表里的 MMIO cap，映射整段 linear
 * framebuffer 并写入彩色渐变。只依赖公开 device ABI，不假设 Kernel 布局。
 */
#include <stdint.h>

#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e455356474131) /* "ONESVGA1" */
#define DISPI_VA UINT64_C(0x70000000)

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t mmio_handle;
    uint64_t virtual_address;
    uint64_t length;
    /* 第二个 MMIO aperture：Bochs dispi 寄存器，用于读取当前显示模式。 */
    uint64_t dispi_handle;
    uint64_t dispi_length;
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
     * 显示模式不从假设来：Bochs dispi 寄存器在 BAR2 的 0x500 起始处，
     * index 1/2/3 分别是 xres/yres/bpp。读不到就 fail，不猜。
     */
    uint32_t xres = 0, yres = 0, bpp = 0;
    if (boot->dispi_handle && boot->dispi_length >= 0x600) {
        zero_experimental_device_mmio_map_request_t dispi = {0};
        dispi.size = sizeof(dispi);
        dispi.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
        /* MAP 长度必须是页粒度；dispi 寄存器在 0x500，一页足够。 */
        dispi.length = ZERO_PAGE_SIZE;
        dispi.target_virtual_address = DISPI_VA;
        dispi.request_identity.low = UINT64_C(0x4f4e455356474134);
        dispi.request_identity.high = UINT64_C(0x1122334455667789);
        dispi.protections = ZERO_EXPERIMENTAL_DEVICE_MMIO_PROT_READ;
        dispi.mapping_flags = ZERO_EXPERIMENTAL_DEVICE_MMIO_MAP_FIXED_NOREPLACE;
        long dispi_mapping = invoke6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_MMIO_MAP,
                                     boot->dispi_handle, (uint64_t)&dispi,
                                     0, 0, 0, 0);
        if (dispi_mapping <= 0) {
            status = 44;
            goto finish;
        }
        volatile uint16_t *dispi_regs =
            (volatile uint16_t *)(DISPI_VA + 0x500);
        xres = dispi_regs[1];
        yres = dispi_regs[2];
        bpp = dispi_regs[3];
        (void)invoke6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_MMIO_UNMAP,
                      dispi_mapping, 0, 0, 0, 0, 0);
        if (xres == 0 || yres == 0 || (bpp != 16 && bpp != 32)) {
            status = 45;
            goto finish;
        }
    } else {
        status = 46;
        goto finish;
    }
    uint64_t pitch = (uint64_t)xres * (bpp / 8);
    uint64_t pixels = (uint64_t)yres * xres;
    if (pitch * yres > boot->length) {
        status = 47;
        goto finish;
    }
    if (bpp == 32) {
        volatile uint32_t *fb = (volatile uint32_t *)boot->virtual_address;
        for (uint32_t y = 0; y < yres; y++) {
            uint32_t row = (uint32_t)(pitch / 4) * y;
            for (uint32_t x = 0; x < xres; x++) {
                uint32_t r = (x * 255u) / (xres ? xres - 1 : 1);
                uint32_t g = (y * 255u) / (yres ? yres - 1 : 1);
                uint32_t b = (((x >> 5) + (y >> 5)) & 1u) ? 224u : 64u;
                fb[row + x] = (r << 16) | (g << 8) | b;
            }
        }
    } else {
        volatile uint16_t *fb = (volatile uint16_t *)boot->virtual_address;
        for (uint32_t y = 0; y < yres; y++) {
            uint32_t row = (uint32_t)(pitch / 2) * y;
            for (uint32_t x = 0; x < xres; x++) {
                uint32_t r = ((x * 31u) / (xres ? xres - 1 : 1)) << 11;
                uint32_t g = ((y * 63u) / (yres ? yres - 1 : 1)) << 5;
                uint32_t b = (((x >> 5) + (y >> 5)) & 1u) ? 31u : 4u;
                fb[row + x] = (uint16_t)(r | g | b);
            }
        }
    }
    (void)pixels;
    /* 显式拆除映射，避免 child 退出路径等待仍在的 MMIO 映射。 */
    if (invoke6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_MMIO_UNMAP, mapping,
                0, 0, 0, 0, 0) != 0) {
        status = 42;
        goto finish;
    }
    status = 0;
finish:
    invoke6(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}
