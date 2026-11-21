/*
 * PS/2 事件 client：只持有 root 派生的 endpoint receive cap，阻塞收
 * ones_ps2_event_t。它不碰设备、不碰 PIO/IRQ，也不认识扫描码或鼠标包——
 * 只认事件记录。
 *
 * 判据（require_pointer 打开时）：同一个键先 press 再 release，并且至少收到
 * 一次真实指针位移。两条判据分别证明键盘链路与 AUX 链路，缺一不算通过。
 */
#include <stdint.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>

#include "event.h"
#include "probe_boot.h"

#define CLIENT_EVENT_FLAGS \
    (ONES_PS2_EVENT_PRESSED | ONES_PS2_EVENT_SYNTHESIZED)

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
    const volatile ps2_probe_client_boot_t *boot =
        (const volatile ps2_probe_client_boot_t *)boot_va;
    uint64_t status = 40;
    if (!boot || boot->magic != PS2_PROBE_CLIENT_BOOT_MAGIC || boot->event_handle == 0
            || boot->wait_budget_ns == 0)
        goto finish;

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) {
        status = 41;
        goto finish;
    }
    uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;

    int saw_press = 0;
    int saw_release = 0;
    int saw_other = 0;
    int pointer_moves = 0;
    int32_t first_dx = 0;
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
        if (received == -SYSCALL_EOBJCLOSED) {
            /* 驱动退出后 root 关掉发送侧：这一条才是正常收尾，不靠超时。 */
            if (!(saw_press && saw_release))
                status = 74;
            else if (boot->require_pointer && !pointer_moves)
                status = 76;
            else if (boot->require_pointer && first_dx != boot->expected_dx)
                status = 77;
            else
                status = 0;
            goto finish;
        }
        if (received == -SYSCALL_ETIMEDOUT || received == -SYSCALL_EAGAIN) {
            /*
             * 70 = 一条事件都没有；73 = 只收到别的键；72 = 有 press 无 release；
             * 75 = 判据都到了但通道一直没关（关闭语义没生效）；
             * 76 = 收到过指针事件但位移恒为 0（包解析出来了，没有移动量）；
             * 77 = 有位移但和注入量不符（解析出的 dx 不是注入的 dx）。
             */
            if (saw_press && saw_release)
                status = boot->require_pointer && !pointer_moves ? 76 : 75;
            else
                status = saw_press ? 72 : (saw_other ? 73 : 70);
            goto finish;
        }
        if (received != 0) {
            status = 42;
            goto finish;
        }
        if (receive.descriptor.inline_length != sizeof(ones_ps2_event_t)) {
            status = 43;
            goto finish;
        }
        if (receive.event.kind == ONES_PS2_EVENT_KIND_POINTER) {
            /* 指针事件的 flags 恒为 0：按键状态在 buttons，位移在 dx/dy。 */
            if (receive.event.flags != 0 || receive.event.padding != 0) {
                status = 45;
                goto finish;
            }
            if (receive.event.dx || receive.event.dy) {
                if (!pointer_moves)
                    first_dx = receive.event.dx;
                pointer_moves++;
            }
            continue;
        }
        if ((receive.event.flags & ~CLIENT_EVENT_FLAGS) != 0
                || receive.event.kind != ONES_PS2_EVENT_KIND_KEY) {
            status = 43;
            goto finish;
        }
        if (receive.event.code != boot->expected_code) {
            saw_other = 1;
            continue;
        }
        if (receive.event.flags & ONES_PS2_EVENT_PRESSED) {
            saw_press = 1;
            continue;
        }
        /*
         * 注入可以在控制器初始化中途开始，那一对按键可能只剩 release 被送来。
         * 单独一条 release 不构成"顺序错了"的证据，忽略它等下一对完整的。
         */
        if (!saw_press)
            continue;
        saw_release = 1;
    }
finish:
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}
