#include "driver.h"

#include <zero/experimental/clock.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>

#include "controller.h"
#include "ps2_capability.h"

/* 有投递却没字节：初始化期间被锁存的边沿，有界重试后仍不行才算失败。 */
#define ONES_PS2_MAX_SPURIOUS 8u
/* 一次投递最多读走的字节数；给足前缀 + 成对按键，又不无限循环。 */
#define ONES_PS2_MAX_BYTES_PER_DELIVERY 8u

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f)
{
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = e;
    register uint64_t sixth asm("r9") = f;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth), "r"(sixth)
                 : "rcx", "r11", "memory");
    return (long)number;
}

/* 返回 1 = 读到，0 = 没有待读字节，负值 = 端口访问失败。 */
static int take_queued_byte(const ones_ps2_io_ops_t *io, uint8_t *out)
{
    uint8_t status = 0;
    if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
        return -1;
    if (!(status & ONES_PS2_STATUS_OUTPUT_FULL))
        return 0;
    if (status & ONES_PS2_STATUS_AUX_DATA)
        return -2;
    return io->read(ONES_PS2_DATA_PORT, out, io->context) == 0 ? 1 : -1;
}

static int ack(uint64_t handle,
        const zero_experimental_device_irq_delivery_t *delivery, uint32_t flags)
{
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK, handle,
        delivery->delivery_identity.low, delivery->delivery_identity.high,
        flags, 0, 0) == 0 ? 0 : -1;
}

uint64_t ones_ps2_driver_run(const ones_ps2_driver_boot_t *boot,
        const ones_ps2_driver_client_t *client)
{
    if (!boot || !client || boot->magic != ONES_PS2_DRIVER_BOOT_MAGIC
            || boot->data_handle == 0 || boot->status_handle == 0
            || boot->irq_handle == 0
            || boot->data_handle == boot->status_handle
            || boot->data_port != ONES_PS2_DATA_PORT
            || boot->status_port != ONES_PS2_STATUS_PORT
            || boot->wait_budget_ns == 0)
        return 40;

    ones_ps2_capability_io_t context = {
        .data_handle = boot->data_handle,
        .status_handle = boot->status_handle,
        .data_port = (uint16_t)boot->data_port,
        .status_port = (uint16_t)boot->status_port,
    };
    ones_ps2_io_ops_t ops;
    ones_ps2_capability_ops(&context, &ops);

    ones_ps2_controller_t controller;
    int ret = ones_ps2_controller_init(&controller, &ops);
    if (ret != 0)
        return 100 + (uint64_t)(-ret);

    /* 先排空：后面读到的字节才是“这次投递”带来的。 */
    if (ones_ps2_flush(&controller) != 0)
        return 41;

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        return 42;
    uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM,
            boot->irq_handle, 0, 0, 0, 0, 0) != 0)
        return 43;

    ones_ps2_keyboard_t keyboard = {0};
    unsigned spurious = 0;
    int saw_delivery = 0;
    for (;;) {
        if (client->stop && client->stop(client->context))
            return 0;
        zero_experimental_device_irq_wait_request_t request;
        __builtin_memset(&request, 0, sizeof(request));
        request.size = sizeof(request);
        request.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
        request.deadline_ns = deadline;
        long waited = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT,
            boot->irq_handle, (uint64_t)&request, 0, 0, 0, 0);
        if (waited == -SYSCALL_ETIMEDOUT)
            return saw_delivery ? 65 : 60;
        if (waited != 0)
            return 61;
        saw_delivery = 1;

        zero_experimental_device_irq_delivery_t delivery;
        __builtin_memset(&delivery, 0, sizeof(delivery));
        long bytes = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_DELIVERY_READ,
            boot->irq_handle, (uint64_t)&delivery, sizeof(delivery), 0, 0, 0);
        if (bytes != (long)sizeof(delivery)
                || delivery.header.type
                    != ZERO_EXPERIMENTAL_DEVICE_RECORD_IRQ_DELIVERY
                || delivery.header.size != sizeof(delivery)
                || delivery.delivery_sequence == 0
                || delivery.delivery_identity.high
                    != delivery.delivery_sequence)
            return 62;

        /*
         * 一次投递读干缓冲。edge IRQ 下只读一个字节会让队列常非空、IRQ 线
         * 常高，之后不再有新边沿（实测卡在配不出 press+release）。
         */
        unsigned drained = 0;
        for (;; drained++) {
            if (drained >= ONES_PS2_MAX_BYTES_PER_DELIVERY)
                return 70;
            uint8_t byte = 0;
            int queued = take_queued_byte(&ops, &byte);
            if (queued < 0)
                return 63;
            if (queued == 0)
                break;
            /* 交付失败只记入 dropped，不把本次投递当成错误。 */
            (void)ones_ps2_keyboard_byte(&keyboard, byte, client->sink,
                client->context);
        }
        if (drained == 0) {
            /* 有投递无字节：锁存的旧边沿。ACK+REARM 后继续等，次数有界。 */
            if (++spurious > ONES_PS2_MAX_SPURIOUS)
                return 64;
            if (ack(boot->irq_handle, &delivery,
                    ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM) != 0)
                return 66;
            continue;
        }
        if (client->stop && client->stop(client->context)) {
            /* 收尾：ACK 的 flags 不能为 0（Kernel 拒绝）。 */
            return ack(boot->irq_handle, &delivery,
                ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_KEEP_MASKED) == 0 ? 0 : 68;
        }
        if (ack(boot->irq_handle, &delivery,
                ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM) != 0)
            return 67;
    }
}
