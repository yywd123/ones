/*
 * PS/2 claim 切片的 child：只消费 root 安装到它表里的 capability。
 *
 * 本切片证明 IRQ 投递 + 扫描码解析：初始化 i8042（配置字节打开键盘中断）→
 * 排空残留 → ARM IRQ 1 → 每次阻塞等待投递 → 读完投递记录之后才从数据端口取
 * 那一个字节 → 喂给 decode.c 的解析器。要求同一个键先出 press 再出 release：
 * 中间那次 `F0` 前缀必须 ACK+REARM 才能等到下一条投递。
 *
 * 仍不证明：input dispatcher、按键布局、多设备共享、真实硬件。
 */
#include <stdint.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/device.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>

#include "controller.h"
#include "keyboard.h"
#include "ps2_capability.h"

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e455350533242) /* "ONESPS2B" */

/* Set 2 下 'a' 的键码。解析器给出 code 与 press/release，不再比对原始字节。 */
#define ONES_PS2_EXPECTED_CODE 0x1cu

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

typedef struct event_sink_context {
    uint64_t handle;
    int saw_press;
    int saw_release;
} event_sink_context_t;

typedef struct event_message {
    zero_experimental_endpoint_send_descriptor_t descriptor;
    ones_ps2_event_t event;
} event_message_t;

/*
 * 事件出口。发送是非阻塞的：队列满就丢这一条，由 keyboard 模块在下次喂字节前
 * 补发 release，客户端不会因此永久卡键。
 */
static int deliver(void *opaque, const ones_ps2_event_t *event)
{
    event_sink_context_t *context = opaque;
    if (!context->handle)
        return 0;
    event_message_t message;
    __builtin_memset(&message, 0, sizeof(message));
    message.descriptor.size = sizeof(message);
    message.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
    message.descriptor.inline_offset =
        (uint32_t)__builtin_offsetof(event_message_t, event);
    message.descriptor.inline_length = sizeof(ones_ps2_event_t);
    message.event = *event;
    if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SEND, context->handle,
            (uint64_t)&message, 0, 0, 0, 0) != 0)
        return -1;
    if (event->code == ONES_PS2_EXPECTED_CODE) {
        if (event->flags & ONES_PS2_EVENT_PRESSED)
            context->saw_press = 1;
        else if (context->saw_press)
            context->saw_release = 1;
    }
    return 0;
}

/* 有投递却没字节：初始化期间被锁存的边沿，有界重试后仍不行才算失败。 */
#define ONES_PS2_MAX_SPURIOUS 8u
/* 一次投递最多读走的字节数；给足前缀 + 成对按键，又不无限循环。 */
#define ONES_PS2_MAX_BYTES_PER_DELIVERY 8u

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t data_handle;
    uint64_t status_handle;
    uint64_t irq_handle;
    /* 事件出口：endpoint send cap（T-INPUT-2 才使用）。 */
    uint64_t event_handle;
    uint64_t data_port;
    uint64_t status_port;
    uint64_t wait_budget_ns;
} child_bootstrap_t;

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

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused)
{
    (void)unused;
    const volatile child_bootstrap_t *boot =
        (const volatile child_bootstrap_t *)boot_va;
    uint64_t status = 40;
    if (!boot || boot->magic != CHILD_BOOT_MAGIC
            || boot->data_handle == 0 || boot->status_handle == 0
            || boot->irq_handle == 0
            || boot->data_handle == boot->status_handle
            || boot->data_port != ONES_PS2_DATA_PORT
            || boot->status_port != ONES_PS2_STATUS_PORT
            || boot->wait_budget_ns == 0)
        goto finish;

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
    if (ret != 0) {
        /* 100 + 步号：哪一步握手失败一眼可见。 */
        status = 100 + (uint64_t)(-ret);
        goto finish;
    }

    /* 先排空：后面读到的字节才是“这次投递”带来的。 */
    if (ones_ps2_flush(&controller) != 0) {
        status = 41;
        goto finish;
    }

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) {
        status = 42;
        goto finish;
    }
    uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM,
            boot->irq_handle, 0, 0, 0, 0, 0) != 0) {
        status = 43;
        goto finish;
    }

    ones_ps2_keyboard_t keyboard = {0};
    event_sink_context_t sink = { .handle = boot->event_handle };
    unsigned spurious = 0;
    int saw_delivery = 0;
    for (;;) {
        zero_experimental_device_irq_wait_request_t request;
        __builtin_memset(&request, 0, sizeof(request));
        request.size = sizeof(request);
        request.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
        request.flags = 0;
        request.deadline_ns = deadline;
        long waited = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT,
            boot->irq_handle, (uint64_t)&request, 0, 0, 0, 0);
        if (waited == -SYSCALL_ETIMEDOUT) {
            /*
             * 60 = 一次投递都没等到；65 = 等到过投递，但没凑齐同一个键的
             * press+release。两者都不算成功。
             */
            status = (uint64_t)(saw_delivery ? 65 : 60);
            goto finish;
        }
        if (waited != 0) {
            status = 61;
            goto finish;
        }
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
                    != delivery.delivery_sequence) {
            status = 62;
            goto finish;
        }

        /*
         * 一次投递读干缓冲。edge IRQ 下只读一个字节会让队列常非空、IRQ 线
         * 常高，之后不再有新边沿（实测卡在配不出 press+release）。
         */
        unsigned drained = 0;
        for (;; drained++) {
            if (drained >= ONES_PS2_MAX_BYTES_PER_DELIVERY) {
                status = 70;
                goto finish;
            }
            uint8_t byte = 0;
            int queued = take_queued_byte(&ops, &byte);
            if (queued < 0) {
                status = 63;
                goto finish;
            }
            if (queued == 0)
                break;
            /* 交付失败只记入 dropped，不把本次投递当成错误。 */
            (void)ones_ps2_keyboard_byte(&keyboard, byte, deliver, &sink);
        }
        if (drained == 0) {
            /* 有投递无字节：锁存的旧边沿。ACK+REARM 后继续等，次数有界。 */
            if (++spurious > ONES_PS2_MAX_SPURIOUS) {
                status = 64;
                goto finish;
            }
            if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK,
                    boot->irq_handle, delivery.delivery_identity.low,
                    delivery.delivery_identity.high,
                    ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM, 0, 0) != 0) {
                status = 66;
                goto finish;
            }
            continue;
        }
        if (sink.saw_press && sink.saw_release) {
            /* ACK 的 flags 不能为 0（Kernel 拒绝）；KEEP_MASKED 即收尾。 */
            if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK,
                    boot->irq_handle, delivery.delivery_identity.low,
                    delivery.delivery_identity.high,
                    ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_KEEP_MASKED, 0, 0) != 0) {
                status = 68;
                goto finish;
            }
            status = 0;
            goto finish;
        }
        /* 还没凑齐 press+release：REARM 等下一个字节的投递。 */
        if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK,
                boot->irq_handle, delivery.delivery_identity.low,
                delivery.delivery_identity.high,
                ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM, 0, 0) != 0) {
            status = 67;
            goto finish;
        }
    }
finish:
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}
