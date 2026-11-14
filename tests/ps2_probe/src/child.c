/*
 * PS/2 probe 的 driver 进程：把 boot 交给驱动，把事件经 endpoint 送给 client。
 * 驱动逻辑本身在 drivers/ps2/src/driver.c；这里只有 probe 侧的出口与判据。
 */
#include <stdint.h>

#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>
#include <zero/runtime.h>

#include "driver.h"
#include "keyboard.h"
#include "probe_boot.h"

typedef struct probe_sink {
    uint64_t handle;
    uint64_t expected_code;
    int saw_press;
    int saw_release;
} probe_sink_t;

typedef struct event_message {
    zero_experimental_endpoint_send_descriptor_t descriptor;
    ones_ps2_event_t event;
} event_message_t;

/*
 * 事件出口。发送是非阻塞的：队列满就丢这一条，由键盘层在下次喂字节前补发
 * release，客户端不会因此永久卡键。
 */
static int deliver(void *opaque, const ones_ps2_event_t *event)
{
    probe_sink_t *sink = opaque;
    if (!sink->handle)
        return 0;
    event_message_t message;
    __builtin_memset(&message, 0, sizeof(message));
    message.descriptor.size = sizeof(message);
    message.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
    message.descriptor.inline_offset =
        (uint32_t)__builtin_offsetof(event_message_t, event);
    message.descriptor.inline_length = sizeof(ones_ps2_event_t);
    message.event = *event;
    if (zero_syscall6(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SEND, sink->handle,
            (uint64_t)&message, 0, 0, 0, 0) != 0)
        return -1;
    if (event->code == sink->expected_code) {
        if (event->flags & ONES_PS2_EVENT_PRESSED)
            sink->saw_press = 1;
        else if (sink->saw_press)
            sink->saw_release = 1;
    }
    return 0;
}

/* 期望键的 press+release 都交付成功，驱动就可以收尾。 */
static int stop(void *opaque)
{
    probe_sink_t *sink = opaque;
    return sink->saw_press && sink->saw_release;
}

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused)
{
    (void)unused;
    const volatile ps2_probe_driver_boot_t *boot =
        (const volatile ps2_probe_driver_boot_t *)boot_va;
    if (!boot)
        process_exit(40);
    probe_sink_t sink = {
        .handle = boot->event_handle,
        .expected_code = 0x1cu, /* Set 2 下 'a' 的键码 */
    };
    ones_ps2_driver_client_t client = {
        .sink = deliver,
        .stop = stop,
        .context = &sink,
    };
    ones_ps2_driver_boot_t driver_boot = boot->driver;
    process_exit(ones_ps2_driver_run(&driver_boot, &client));
}
