/* 独立测试成员；不进入普通init或Kernel。 */
#include <zero/experimental/execution.h>
#ifdef ONES_IPC_PROBE
#include <zero/experimental/clock.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/endpoint.h>
static long invoke(uint64_t n, uint64_t a, uint64_t b) {
    register uint64_t fourth asm("r10") = 0;
    register uint64_t fifth asm("r8") = 0;
    asm volatile("int $0x80" : "+a"(n) : "D"(a), "S"(b), "d"(UINT64_C(0)),
        "r"(fourth), "r"(fifth) : "rcx", "r11", "memory");
    return (long)n;
}
__attribute__((noreturn)) void child_entry(uint64_t request, uint64_t reply) {
#ifdef ONES_PEER_DEATH_WAITER
    (void)request;
    (void)reply;
    invoke(SYSCALL_PROCESS_EXIT, 0, 0);
    __builtin_trap();
#else
    uint64_t status = 201;
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0);
    if (now < 0) goto finish;
    /* request只有RECEIVE；验证错误方向不能成为第二个事件生产者。 */
    zero_experimental_endpoint_send_descriptor_t denied_send = {
        .size = sizeof(denied_send), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
    };
    status = 204;
    if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SEND, request,
        (uint64_t)&denied_send) != -SYSCALL_EPERM) goto finish;
    status = 201;
    zero_experimental_endpoint_receive_descriptor_t receive = {
        .size = sizeof(receive), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        .flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT,
        .deadline_ns = (uint64_t)now + UINT64_C(3000000000),
    };
    if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_RECEIVE, request, (uint64_t)&receive)
        || receive.inline_length || receive.attachment_count
        || receive.transaction_tag != UINT64_C(0x4f4e4553495043)
        || (receive.opcode != 0 && receive.opcode != 7)) goto finish;
    zero_experimental_endpoint_send_descriptor_t send = {
        .size = sizeof(send), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        .transaction_tag = receive.transaction_tag, .opcode = receive.opcode + 1,
    };
    status = 202;
    if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SEND, reply, (uint64_t)&send)) goto finish;
    status = 203;
    if (invoke(SYSCALL_CAP_CLOSE, request, 0) || invoke(SYSCALL_CAP_CLOSE, reply, 0)) goto finish;
    status = receive.opcode;
finish:
    invoke(SYSCALL_PROCESS_EXIT, status, 0);
    __builtin_trap();
#endif
}
#else
__attribute__((noreturn)) void child_entry(uint64_t status) {
    uint64_t number = SYSCALL_PROCESS_EXIT;
    asm volatile("int $0x80" : "+a"(number) : "D"(status), "S"(UINT64_C(0)),
        "d"(UINT64_C(0)) : "rcx", "r11", "memory");
    __builtin_trap();
}
#endif
