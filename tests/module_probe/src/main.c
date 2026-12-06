/* 真第三方库的装载证人：成员 "module" 是一个链接好的 ET_EXEC（RX + RW 两段），
 * root 只做"从 bundle 取字节 → elf_load → 起线程 → 看退出码"。
 *
 * 模块自己调 os-terminal 的 terminal_new()，成不成编进退出码：
 *   0x5a = 建出来了，0x5b = 返回 NULL。
 */
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/wait.h>
#include <zero/runtime.h>

#include "bundle_member.h"
#include "elf_loader.h"

/* 栈放在模块影像之外：RW 段带 6 MiB 堆区，装载时按 2 MiB 粒度取整，
 * 所以真实占用到 0xd00000 附近。 */
#define MODULE_STACK_VA UINT64_C(0x1000000)
#define MODULE_STACK_BYTES (16 * ZERO_PAGE_SIZE)
#define MODULE_EXPECTED_STATUS UINT64_C(0x5a)
#define WAIT_BUDGET_NS UINT64_C(5000000000)

static long invoke(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                   uint64_t a3, uint64_t a4, uint64_t a5)
{
    return (long)zero_syscall6(number, a0, a1, a2, a3, a4, a5);
}

static __attribute__((noreturn)) void fail(uint64_t status, long process)
{
    if (process > 0)
        (void)invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_TERMINATE,
                     (uint64_t)process, 0, 0, 0, 0, 0);
    process_exit(status);
}

/* 成功路径走 THREAD_EXIT（完成类别是 thread-exit），失败才 process_exit(状态)。 */
__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_quota_domain || facts.page_size != ZERO_PAGE_SIZE)
        fail(101, 0);

    ones_bundle_member_t module;
    if (ones_bundle_find(facts.bundle_address, facts.bundle_bytes, "module", &module))
        fail(102, 0);   /* 尾部没有 module 成员 */

    zero_experimental_construction_process_create_descriptor_t create = {
        .size = sizeof(create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .quota_domain = facts.root_quota_domain,
        .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = 0x4d4f44554c45ULL,
    };
    long process = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
                          (uint64_t)&create, 0, 0, 0, 0, 0);
    if (process < 0)
        fail(103, 0);

    uint64_t entry = 0;
    if (elf_load((uint64_t)process, module.bytes, module.size, &entry))
        fail(104, process);

    long stack = invoke(SYSCALL_MEMORY_CREATE, MODULE_STACK_BYTES,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (stack < 0)
        fail(0x300u + (uint64_t)(-stack), process);
    long mapped = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
                         (uint64_t)stack, (uint64_t)process, MODULE_STACK_VA,
                         MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0);
    if (mapped)
        fail(0x340u + (uint64_t)(mapped < 0 ? -mapped : mapped), process);

    zero_experimental_construction_thread_create_request_t thread = {
        .size = sizeof(thread),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .process = (uint64_t)process,
        .instruction_pointer = entry,
        .stack_pointer = MODULE_STACK_VA + MODULE_STACK_BYTES - 16,
        .stack_base = MODULE_STACK_VA,
        .stack_size = MODULE_STACK_BYTES,
        .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START
            | CAP_RIGHT_CLOSE,
    };
    long created = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_CREATE,
                          (uint64_t)&thread, 0, 0, 0, 0, 0);
    if (created < 0)
        fail(106, process);
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_START,
               (uint64_t)created, 0, 0, 0, 0, 0))
        fail(107, process);

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(108, process);
    zero_experimental_wait_process_wait_descriptor_t wait = {
        .size = sizeof(wait),
        .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
        .deadline_ns = (uint64_t)now + WAIT_BUDGET_NS,
    };
    long waited = invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT,
                         (uint64_t)process, (uint64_t)&wait, 0, 0, 0, 0);
    if (waited)
        fail(0x120u + (uint64_t)(waited < 0 ? -waited : waited), process);
    if (wait.exit_record.record_size != sizeof(wait.exit_record))
        fail(0x140u + wait.exit_record.record_size, process);
    if (wait.exit_record.reason == ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_USER_FAULT)
        /* 借状态字把现场带出来：高 8 位是向量，低 32 位是 rip。 */
        fail(((uint64_t)wait.exit_record.fault_vector << 56)
            | ((wait.exit_record.fault_instruction_pointer & 0xffffffu) << 24)
            | (wait.exit_record.fault_address & 0xffffu), process);
    if (wait.exit_record.reason != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL)
        fail(0x180u + wait.exit_record.reason, process);
    if (wait.exit_record.status != MODULE_EXPECTED_STATUS)
        fail(0x200u + wait.exit_record.status, process);

    static const char message[] =
        "ones: ring-3 module built from a real third-party static library "
        "(RX + RW segments) loaded out of the bundle tail\n";
    (void)invoke(SYSCALL_DEBUG_WRITE, (uint64_t)message, sizeof(message) - 1,
                 0, 0, 0, 0);
    (void)invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
