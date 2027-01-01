/*
 * PS/2 probe 的 driver 进程：把 boot 交给驱动，把事件经 endpoint 送给 client。
 * 驱动逻辑本身在 drivers/ps2/src/driver.c；这里只有 probe 侧的出口与判据。
 *
 * 同一个进程跑两个线程：role 0 = 键盘（做控制器初始化），role 1 = 指针。
 * root 为两个线程各建一个栈、各给一个 initial_argument1，用同一个入口地址。
 */
#include <stdint.h>

#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>
#include <zero/runtime.h>

#include "driver.h"
#include "event.h"
#include "probe_boot.h"
#include <zero/experimental/endpoint_syscall.h>

typedef struct probe_sink {
    uint64_t handle;
    ps2_probe_sink_state_t *state;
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
    if (zero_experimental_endpoint_send(sink->handle, &message.descriptor) != 0)
        return -1;
    ps2_probe_sink_state_t *state = sink->state;
    if (event->kind == ONES_PS2_EVENT_KIND_KEY) {
        if (event->code != state->expected_code)
            return 0;
        if (event->flags & ONES_PS2_EVENT_PRESSED) {
            __atomic_store_n(&state->saw_press, 1u, __ATOMIC_RELEASE);
        } else if (__atomic_load_n(&state->saw_press, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&state->saw_release, 1u, __ATOMIC_RELEASE);
        }
        return 0;
    }
    if (event->kind == ONES_PS2_EVENT_KIND_POINTER && (event->dx || event->dy)) {
        __atomic_fetch_add(&state->moves, 1u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&state->saw_move, 1u, __ATOMIC_RELEASE);
    }
    return 0;
}

/* 本角色的完成判据：键盘要期望键的 press+release，指针要一次真实位移。 */
static int done(void *opaque, uint32_t role)
{
    probe_sink_t *sink = opaque;
    ps2_probe_sink_state_t *state = sink->state;
    if (role == ONES_PS2_ROLE_KEYBOARD)
        return __atomic_load_n(&state->saw_press, __ATOMIC_ACQUIRE)
            && __atomic_load_n(&state->saw_release, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&state->saw_move, __ATOMIC_ACQUIRE) != 0;
}

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t role)
{
    const volatile ps2_probe_driver_boot_t *boot =
        (const volatile ps2_probe_driver_boot_t *)boot_va;
    if (!boot || boot->probe_va == 0)
        process_exit(40);
    probe_sink_t sink = {
        .handle = boot->event_handle,
        .state = (ps2_probe_sink_state_t *)(uintptr_t)boot->probe_va,
    };
    /* 期望键码是 probe 的判据，不是驱动的知识：记分页由两个线程共用。 */
    __atomic_store_n(&sink.state->expected_code, UINT64_C(0x1c),
        __ATOMIC_RELEASE);
    ones_ps2_driver_client_t client = {
        .sink = deliver,
        .done = done,
        .context = &sink,
    };
    ones_ps2_driver_boot_t driver_boot = boot->driver;
    uint64_t status = ones_ps2_driver_thread(&driver_boot, &client,
        (uint32_t)role);
    if (status != 0) {
        /*
         * 失败时把 sink 已经看到的东西编进状态码（0x1_0000 标记 + 低 3 位
         * press/release/move）：没有它，60/65/82/83 分不清"没收到""只收到一半"。
         */
        ps2_probe_sink_state_t *state = sink.state;
        status = (status << 8) | 0x10000u
            | (__atomic_load_n(&state->saw_press, __ATOMIC_ACQUIRE) ? 1u : 0u)
            | (__atomic_load_n(&state->saw_release, __ATOMIC_ACQUIRE) ? 2u : 0u)
            | (__atomic_load_n(&state->saw_move, __ATOMIC_ACQUIRE) ? 4u : 0u);
    }
    process_exit(status);
}
