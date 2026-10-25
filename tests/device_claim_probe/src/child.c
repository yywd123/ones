/* COM2 claim 切片的 INERT child：只消费已安装的 PIO cap 并写一个字节。 */
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e4553434c4131) /* "ONESCLA1" */

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t pio_handle;
    uint64_t byte;
    uint64_t reserved;
} child_bootstrap_t;

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = 0;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth) : "rcx", "r11", "memory");
    return (long)number;
}

static long pio_write(uint64_t handle, uint64_t offset, uint32_t width,
                      uint32_t value) {
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE, handle, offset,
                  width, value);
}

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused) {
    (void)unused;
    const volatile child_bootstrap_t *boot =
        (const volatile child_bootstrap_t *)boot_va;
    uint64_t status = 31;
    if (!boot || boot->magic != CHILD_BOOT_MAGIC || boot->pio_handle == 0)
        goto finish;
    /* 中性 8N1、关中断、清 FIFO；不依赖 Kernel 预先初始化 COM2。 */
    status = 32;
    if (pio_write(boot->pio_handle, 3, 1, 0x03)) goto finish;
    status = 33;
    if (pio_write(boot->pio_handle, 1, 1, 0x00)) goto finish;
    status = 34;
    if (pio_write(boot->pio_handle, 2, 1, 0x07)) goto finish;
    status = 35;
    if (pio_write(boot->pio_handle, 0, 1, (uint32_t)boot->byte)) goto finish;
    status = 0;
finish:
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0);
    __builtin_trap();
}
