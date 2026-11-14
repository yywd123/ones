/*
 * PS/2 事件 client：只持有 root 派生的 endpoint receive cap，阻塞收
 * ones_ps2_event_t，要求看到同一个键先 press 再 release。它不碰设备、
 * 不碰 PIO/IRQ，也不认识扫描码——只认事件记录。
 */
#include <stdint.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>

#include "keyboard.h"

#define CLIENT_BOOT_MAGIC UINT64_C(0x4f4e455350533243) /* "ONESPS2C" */

#define CLIENT_EVENT_FLAGS \
    (ONES_PS2_EVENT_PRESSED | ONES_PS2_EVENT_SYNTHESIZED)

typedef struct client_bootstrap {
    uint64_t magic;
    uint64_t event_handle;
    uint64_t expected_code;
    uint64_t wait_budget_ns;
    uint64_t reserved;
} client_bootstrap_t;

typedef struct client_receive {
    zero_experimental_endpoint_receive_descriptor_t descriptor;
    ones_ps2_event_t event;
} client_receive_t;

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

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused)
{
    (void)unused;
    const volatile client_bootstrap_t *boot =
        (const volatile client_bootstrap_t *)boot_va;
    uint64_t status = 40;
    if (!boot || boot->magic != CLIENT_BOOT_MAGIC || boot->event_handle == 0
            || boot->wait_budget_ns == 0)
        goto finish;

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) {
        status = 41;
        goto finish;
    }
    uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;

    int saw_press = 0;
    int saw_other = 0;
    for (;;) {
        client_receive_t receive;
        __builtin_memset(&receive, 0, sizeof(receive));
        receive.descriptor.size = sizeof(receive);
        receive.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
        receive.descriptor.flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT;
        receive.descriptor.deadline_ns = deadline;
        receive.descriptor.inline_offset =
            (uint32_t)__builtin_offsetof(client_receive_t, event);
        receive.descriptor.inline_capacity = sizeof(ones_ps2_event_t);
        long received = invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_RECEIVE,
            boot->event_handle, (uint64_t)&receive, 0, 0, 0, 0);
        if (received == -SYSCALL_ETIMEDOUT || received == -SYSCALL_EAGAIN) {
            /* 70 = 一条事件都没有；73 = 只收到别的键；72 = 有 press 无 release。 */
            status = saw_press ? 72 : (saw_other ? 73 : 70);
            goto finish;
        }
        if (received != 0) {
            status = 42;
            goto finish;
        }
        if (receive.descriptor.inline_length != sizeof(ones_ps2_event_t)
                || (receive.event.flags & ~CLIENT_EVENT_FLAGS) != 0) {
            status = 43;
            goto finish;
        }
        if (receive.event.code != boot->expected_code) {
            saw_other = 1;
            continue;
        }
        if (receive.event.flags & ONES_PS2_EVENT_PRESSED)
            saw_press = 1;
        else if (saw_press) {
            status = 0;
            goto finish;
        }
    }
finish:
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}
