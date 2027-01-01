/* 独立测试成员；不进入普通init或Kernel。 */
#include <zero/experimental/execution.h>
#include <zero/runtime.h>
#ifdef ONES_IPC_PROBE
#include <zero/experimental/clock.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/endpoint_syscall.h>

__attribute__((noreturn)) void child_entry(uint64_t request, uint64_t reply) {
#ifdef ONES_PEER_DEATH_WAITER
    (void)request;
    (void)reply;
    process_exit(0);
    __builtin_trap();
#else
    uint64_t status = 201;
    long now = zero_clock_monotonic();
    if (now < 0) goto finish;
    /* request只有RECEIVE；验证错误方向不能成为第二个事件生产者。 */
    zero_experimental_endpoint_send_descriptor_t denied_send = {
        .size = sizeof(denied_send), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
    };
    status = 204;
    if (zero_experimental_endpoint_send(request, &denied_send) != -SYSCALL_EPERM) goto finish;
    status = 201;
    zero_experimental_endpoint_receive_descriptor_t receive = {
        .size = sizeof(receive), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        .flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT,
        .deadline_ns = (uint64_t)now + UINT64_C(3000000000),
    };
    if (zero_experimental_endpoint_receive(request, &receive)
        || receive.inline_length || receive.attachment_count
        || receive.transaction_tag != UINT64_C(0x4f4e4553495043)
        || (receive.opcode != 0 && receive.opcode != 7)) goto finish;
    zero_experimental_endpoint_send_descriptor_t send = {
        .size = sizeof(send), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        .transaction_tag = receive.transaction_tag, .opcode = receive.opcode + 1,
    };
    status = 202;
    if (zero_experimental_endpoint_send(reply, &send)) goto finish;
    status = 203;
    if (zero_cap_close(request) || zero_cap_close(reply)) goto finish;
    status = receive.opcode;
finish:
    process_exit(status);
    __builtin_trap();
#endif
}
#else
__attribute__((noreturn)) void child_entry(uint64_t status) {
    process_exit(status);
    __builtin_trap();
}
#endif
