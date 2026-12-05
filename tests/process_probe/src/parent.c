/* 独立子程序的公开construction/WAIT证人。终态dump只作诊断，不是完整测试completion协议。 */
#include <zero/experimental/construction.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/wait.h>
#include "child_image.h"
#ifdef ONES_IPC_PROBE
#include <zero/experimental/endpoint.h>
#endif

static long invoke(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = 0;
    asm volatile("int $0x80" : "+a"(n) : "D"(a), "S"(b), "d"(c),
        "r"(fourth), "r"(fifth) : "rcx", "r11", "memory");
    return (long)n;
}

static __attribute__((noreturn)) void fail(unsigned status, long process) {
    if (process > 0) {
        invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_TERMINATE, process, status, 0, 0);
        long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0);
        if (now >= 0) {
            zero_experimental_wait_process_wait_descriptor_t wait = {
                .size = sizeof(wait), .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
                .deadline_ns = (uint64_t)now + UINT64_C(1000000000),
            };
            invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, process, (uint64_t)&wait, 0, 0);
        }
    }
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0);
    __builtin_trap();
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes) {
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_quota_domain || facts.page_size != ZERO_PAGE_SIZE)
        fail(101, 0);
    for (unsigned trial = 0; trial < 2; ++trial) {
        zero_experimental_construction_process_create_descriptor_t create = {
            .size = sizeof(create), .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
            .quota_domain = facts.root_quota_domain,
            .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
                | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
#ifdef ONES_IPC_PROBE
                | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY
#endif
#ifdef ONES_PEER_DEATH
                | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
#endif
                | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
                | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE | CAP_RIGHT_CLOSE,
            .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
            .audit_cookie = UINT64_C(0x4f4e455350524f42) + trial,
        };
        long process = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
            (uint64_t)&create, 0, 0, 0);
        if (process < 0) fail(102, 0);
#ifdef ONES_IPC_PROBE
        zero_experimental_endpoint_create_descriptor_t endpoint_create = {
            .size = sizeof(endpoint_create), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
            .queue_depth = 1, .maximum_inline_bytes = 1, .maximum_queued_inline_bytes = 1,
            .rights = ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND | ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE
                | ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SHUTDOWN | CAP_RIGHT_DUPLICATE | CAP_RIGHT_CLOSE,
            .capability_flags = CAP_ENTRY_DELEGATABLE,
            .quota_domain = facts.root_quota_domain, .lifetime_owner_process = 0,
        };
#ifdef ONES_PEER_DEATH
        endpoint_create.rights |= ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_INSPECT;
        endpoint_create.lifetime_owner_process = process;
#elif defined(ONES_WAITER_PROBE)
        /* 只读观察登记需要 INSPECT 权；lifetime owner 是另一件事（要 BIND_LIFETIME）。 */
        endpoint_create.rights |= ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_INSPECT;
#endif
        long request_endpoint = invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_CREATE, (uint64_t)&endpoint_create, 0, 0, 0);
        long reply_endpoint = invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_CREATE, (uint64_t)&endpoint_create, 0, 0, 0);
        if (request_endpoint < 0 || reply_endpoint < 0) fail(111, process);
        uint64_t request_rights = ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE | CAP_RIGHT_CLOSE;
#ifdef ONES_BAD_RIGHTS
        request_rights |= ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND;
#endif
        long child_request = invoke(SYSCALL_CAP_DERIVE, request_endpoint, process, request_rights, 0);
        long child_reply = invoke(SYSCALL_CAP_DERIVE, reply_endpoint, process,
            ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND | CAP_RIGHT_CLOSE, 0);
        if (child_request < 0 || child_reply < 0) fail(112, process);
#endif
        long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
            CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL | CAP_RIGHT_CLOSE, 0, 0);
        long stack = invoke(SYSCALL_MEMORY_CREATE, 2 * ZERO_PAGE_SIZE,
            CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0);
        if (code < 0 || stack < 0) fail(103, process);
        if (invoke(SYSCALL_MEMORY_MAP, code, 0x4a00000, MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0)) fail(104, process);
        for (unsigned i = 0; i < sizeof(child_image); ++i)
            ((volatile unsigned char *)0x4a00000)[i] = child_image[i];
        if (invoke(SYSCALL_MEMORY_PROTECT, code, MEMORY_PROT_READ, 0, 0)
            || invoke(SYSCALL_MEMORY_SEAL, code, 0, ZERO_PAGE_SIZE, MEMORY_SEAL_EXEC_FINAL | MEMORY_SEAL_NO_WRITE)
            || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
                code, process, 0x400000, MEMORY_PROT_READ | MEMORY_PROT_EXEC)
            || invoke(SYSCALL_MEMORY_UNMAP, code, 0, 0, 0)
            || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
                stack, process, 0x4800000, MEMORY_PROT_READ | MEMORY_PROT_WRITE)) fail(105, process);
        zero_experimental_construction_thread_create_request_t request = {
            .size = sizeof(request), .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
            .process = process, .instruction_pointer = 0x400000,
            .stack_base = 0x4800000, .stack_size = 2 * ZERO_PAGE_SIZE,
            .stack_pointer = 0x4800000 + 2 * ZERO_PAGE_SIZE - 16,
            .initial_argument0 = trial ? 7 : 0,
            .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START | CAP_RIGHT_CLOSE,
        };
#ifdef ONES_IPC_PROBE
        request.initial_argument0 = (uint64_t)child_request;
        request.initial_argument1 = (uint64_t)child_reply;
#endif
        long thread = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_CREATE, (uint64_t)&request, 0, 0, 0);
        if (thread < 0 || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_START, thread, 0, 0, 0)) fail(106, process);
        long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0);
        if (now < 0) fail(107, process);
#ifdef ONES_PEER_DEATH_WAITER
        zero_experimental_endpoint_receive_descriptor_t death_receive = {
            .size = sizeof(death_receive), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
            .flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT,
            .deadline_ns = (uint64_t)now + UINT64_C(3000000000),
        };
        if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_RECEIVE, reply_endpoint,
                (uint64_t)&death_receive, 0, 0) !=
#ifdef ONES_BAD_PEER_WAITER
                -SYSCALL_EAGAIN
#else
                -SYSCALL_EOBJCLOSED
#endif
                )
            fail(119, process);
#endif
#ifdef ONES_PEER_DEATH_WAITER
        /* The waiter branch owns the receive operation above. */
#else
#ifdef ONES_IPC_PROBE
        zero_experimental_endpoint_send_descriptor_t send = {
            .size = sizeof(send), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
            .transaction_tag = UINT64_C(0x4f4e4553495043), .opcode = trial ? 7 : 0,
        };
#ifdef ONES_WAITER_PROBE
        /* 先观察登记再唤醒：区分"真的阻塞后被唤醒"与"发送与接收恰好撞上"。
         * SMP1 下必须主动让出 CPU，子进程才可能先跑到 RECEIVE 阻塞。 */
        zero_experimental_endpoint_inspect_descriptor_t waiter = {0};
        int registered = 0;
        for (int spin = 0; spin < 20000 && !registered; ++spin) {
            waiter = (zero_experimental_endpoint_inspect_descriptor_t) {
                .size = sizeof(waiter), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
            };
            if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_INSPECT, request_endpoint,
                    (uint64_t)&waiter, 0, 0)) fail(120, process);
            if (waiter.receive_waiter_count == 1) registered = 1;
            else invoke(SYSCALL_THREAD_YIELD, 0, 0, 0, 0);
        }
        if (!registered) fail(120, process);
#ifdef ONES_BAD_REGISTRATION_PROBE
        /* 红证人：刚观察到登记，却要求它是 0——用来证明上面那次观察真的读到了 1。 */
        if (waiter.receive_waiter_count != 0) fail(122, process);
#endif
#endif
        if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SEND, request_endpoint, (uint64_t)&send, 0, 0)) fail(113, process);

#ifndef ONES_PEER_DEATH
        zero_experimental_endpoint_receive_descriptor_t receive = {
            .size = sizeof(receive), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
            .flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT,
            .deadline_ns = (uint64_t)now + UINT64_C(3000000000),
        };
        long received = invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_RECEIVE, reply_endpoint, (uint64_t)&receive, 0, 0);
        if (received != 0) {
            zero_experimental_wait_process_wait_descriptor_t early_wait = {
                .size = sizeof(early_wait), .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
                .flags = ZERO_EXPERIMENTAL_WAIT_PROCESS_WAIT_NONBLOCK,
            };
            if (invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, process, (uint64_t)&early_wait, 0, 0) == 0
                && early_wait.exit_record.reason == ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
                && early_wait.exit_record.status == 204) fail(117, process);
            fail(114, process);
        }
        if (receive.inline_length || receive.attachment_count
            || receive.transaction_tag != send.transaction_tag) fail(114, process);
        unsigned expected_reply = send.opcode + 1;
#ifdef ONES_BAD_EXPECTATION
        ++expected_reply;
#endif
        if (receive.opcode != expected_reply) fail(115, process);
#ifdef ONES_WAITER_PROBE
        waiter = (zero_experimental_endpoint_inspect_descriptor_t) {
            .size = sizeof(waiter), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        };
        if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_INSPECT, request_endpoint,
                (uint64_t)&waiter, 0, 0)) fail(121, process);
        if (waiter.receive_waiter_count !=
#ifdef ONES_BAD_WAITER_PROBE
                1
#else
                0
#endif
                ) fail(121, process);
#endif
#endif
#endif
#endif
        zero_experimental_wait_process_wait_descriptor_t wait = {
            .size = sizeof(wait), .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
            .deadline_ns = (uint64_t)now + UINT64_C(3000000000),
        };
        if (invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, process, (uint64_t)&wait, 0, 0)
            || wait.exit_record.record_size != sizeof(wait.exit_record)
            || wait.exit_record.record_version != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_RECORD_VERSION
            || wait.exit_record.reason != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
            || !wait.exit_record.process_identity || !wait.exit_record.winning_thread_identity
            || wait.exit_record.audit_cookie != create.audit_cookie) fail(108, process);
        long expected = trial ? 7 : 0;
#ifdef ONES_PEER_DEATH_WAITER
        expected = 0;
#elif defined(ONES_BAD_EXPECTATION)
        expected = 1;
#endif
        if (wait.exit_record.status != expected) fail(109, process);
#ifdef ONES_PEER_DEATH
        zero_experimental_endpoint_inspect_descriptor_t inspect = {
            .size = sizeof(inspect), .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        };
        if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_INSPECT, reply_endpoint,
                (uint64_t)&inspect, 0, 0)
            || inspect.lifecycle !=
#ifdef ONES_BAD_PEER_DEATH
                ZERO_EXPERIMENTAL_ENDPOINT_LIFECYCLE_LIVE
#else
                ZERO_EXPERIMENTAL_ENDPOINT_LIFECYCLE_DEAD
#endif
            || (inspect.state_flags & (ZERO_EXPERIMENTAL_ENDPOINT_STATE_SEND_CLOSED
                | ZERO_EXPERIMENTAL_ENDPOINT_STATE_RECEIVE_CLOSED
                | ZERO_EXPERIMENTAL_ENDPOINT_STATE_OWNER_DEATH_TRIGGERED))
                != (ZERO_EXPERIMENTAL_ENDPOINT_STATE_SEND_CLOSED
                | ZERO_EXPERIMENTAL_ENDPOINT_STATE_RECEIVE_CLOSED
                | ZERO_EXPERIMENTAL_ENDPOINT_STATE_OWNER_DEATH_TRIGGERED)
            || inspect.queue_count != 0) fail(118, 0);
#endif
        long handles[] = { thread, code, stack, process };
#ifdef ONES_IPC_PROBE
        if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SHUTDOWN, request_endpoint,
                ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND | ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_RECEIVE, 0, 0)
            || invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SHUTDOWN, reply_endpoint,
                ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND | ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_RECEIVE, 0, 0)
            || invoke(SYSCALL_CAP_CLOSE, request_endpoint, 0, 0, 0)
            || invoke(SYSCALL_CAP_CLOSE, reply_endpoint, 0, 0, 0)) fail(116, 0);
#endif
        for (unsigned i = 0; i < sizeof(handles) / sizeof(handles[0]); ++i)
            if (invoke(SYSCALL_CAP_CLOSE, handles[i], 0, 0, 0)) fail(110, 0);
        /* WAIT不证明最终回收；成功close也不提升为净页证据。 */
    }
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0);
    __builtin_trap();
}
