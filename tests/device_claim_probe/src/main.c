/*
 * COM2 grant 切片：ones root 从自己的 PIO 根空间切一段 COM2 端口装进 INERT child，
 * child 写一个字节；child 退出后 root 撤销根空间，leaf 连带失效。
 * 设备事实来自固件（firmware window），不经过内核；内核只认范围。
 */
#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/wait.h>
#include "child_image.h"
#include "firmware_discovery.h"

#define COM2_BASE UINT64_C(0x2f8)
#define COM2_LENGTH UINT64_C(8)
#define COM2_BYTE UINT64_C(0x47) /* 'G' */
#define COM2_IRQ UINT64_C(3)

#define CHILD_CODE_VA UINT64_C(0x400000)
#define CHILD_STACK_VA UINT64_C(0x4800000)
#define CHILD_BOOT_VA UINT64_C(0x4900000)
#define PARENT_CODE_VA UINT64_C(0x4a00000)
#define PARENT_BOOT_VA UINT64_C(0x4b00000)
#define CHILD_SHARED_VA UINT64_C(0x4c00000)
#define PARENT_SHARED_VA UINT64_C(0x4d00000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)

/* child 与 root 共用的一页：child 报"即将进入等待"与自己读到的投递记录。 */
typedef struct child_shared {
    volatile uint64_t stage;    /* 1 = 即将进入阻塞 WAIT */
    volatile uint64_t sequence; /* DELIVERY_READ 读到的投递序号 */
    volatile uint64_t gsi;
    volatile uint64_t reserved;
} child_shared_t;

#define CHILD_STAGE_WAITING UINT64_C(1)
#define CHILD_STAGE_REVOKE_WAIT UINT64_C(2)

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e4553434c4131) /* "ONESCLA1" */
#define CHILD_AUDIT_COOKIE UINT64_C(0x4f4e4553434c4133)
#define WAIT_BUDGET_NS UINT64_C(2000000000)

typedef struct child_bootstrap {
    uint64_t magic;
    uint64_t pio_handle;
    uint64_t byte;
    uint64_t reserved;
    uint64_t irq_handle;
    uint64_t irq_gsi;
    uint64_t irq_wait_budget_ns;
    uint64_t reserved1;
} child_bootstrap_t;

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = e;
    register uint64_t sixth asm("r9") = f;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth), "r"(sixth)
                 : "rcx", "r11", "memory");
    return (long)number;
}

static __attribute__((noreturn)) void fail(uint64_t status, long child) {
    if (child > 0) {
        invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_TERMINATE, child,
               status, 0, 0, 0, 0);
        long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (now >= 0) {
            zero_experimental_wait_process_wait_descriptor_t wait = {
                .size = sizeof(wait),
                .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
                .deadline_ns = (uint64_t)now + WAIT_BUDGET_NS,
            };
            invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, child,
                   (uint64_t)&wait, 0, 0, 0, 0);
        }
    }
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes) {
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_quota_domain || facts.page_size != ZERO_PAGE_SIZE)
        fail(101, 0);

    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find((const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle || !fw->region_count || !fw->rsdp_physical)
        fail(128, 0);
    ones_com2_discovery_t discovered;
    if (ones_firmware_discover_com2(fw->handle, fw->region_count,
            fw->rsdp_physical, &discovered) != 0)
        fail(129, 0);
    if (discovered.io_base != COM2_BASE
            || discovered.io_length != COM2_LENGTH || discovered.irq != 3)
        fail(131, 0);

    /* 根空间：每种 kind 只开一次。 */
    long space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
                        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, 0, 0, 0, 0, 0);
    if (space < 0) fail(102, 0);

    zero_experimental_resource_grant_create_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
        .base = discovered.io_base,
        .length = discovered.io_length,
        .rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK,
    };
    long grant = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
                        (uint64_t)space, (uint64_t)&request, 0, 0, 0, 0);
    if (grant < 0) fail(103, 0);

    /* 负例：同一空间里再要一段重叠范围必须被拒。 */
    long overlap = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
                          (uint64_t)space, (uint64_t)&request, 0, 0, 0, 0);
    if (overlap != -SYSCALL_EBUSY) fail(104, 0);

    uint64_t process_rights = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE
        | CAP_RIGHT_CLOSE;
#ifdef ONES_BAD_RIGHTS
    process_rights &= ~ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY;
#endif
    zero_experimental_construction_process_create_descriptor_t create = {
        .size = sizeof(create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .quota_domain = facts.root_quota_domain,
        .rights = process_rights,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = CHILD_AUDIT_COOKIE,
    };
    long child = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
                        (uint64_t)&create, 0, 0, 0, 0, 0);
    if (child < 0) fail(109, 0);
    zero_experimental_construction_process_inspect_descriptor_t inspect = {
        .size = sizeof(inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, child,
               (uint64_t)&inspect, 0, 0, 0, 0)
        || inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || inspect.process_identity == 0)
        fail(110, child);

    long installed = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_INSTALL,
                            (uint64_t)child, (uint64_t)grant, 0, 0, 0, 0);
#ifdef ONES_BAD_RIGHTS
    if (installed >= 0) fail(131, child);
    if (installed != -SYSCALL_EPERM) fail((uint64_t)(-installed), child);
    fail(201, child); /* 预期 EPERM 已命中；用固定红例状态留证 */
#else
    if (installed <= 0) fail(111, child);
#endif

    /*
     * IRQ 根空间：base 是 ISA irq（3 = COM2），length 必须是 1。
     * 走同一套 grant 规则——内核只验范围，不认设备。
     */
    long irq_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
                            ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, 0, 0, 0, 0, 0);
    if (irq_space < 0) fail(141, child);
    zero_experimental_resource_grant_create_request_t irq_request = {
        .size = sizeof(irq_request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ,
        .base = COM2_IRQ,
        .length = 1,
        .rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK,
    };
    long irq_grant = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
                            (uint64_t)irq_space, (uint64_t)&irq_request, 0, 0, 0, 0);
    if (irq_grant < 0) fail(142, child);
    /* 负例：同一空间里再要同一条 IRQ 必须被拒（重叠仲裁，不是无脑发句柄）。 */
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
               (uint64_t)irq_space, (uint64_t)&irq_request, 0, 0, 0, 0)
        != -SYSCALL_EBUSY)
        fail(143, child);
    long installed_irq = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_INSTALL,
                                (uint64_t)child, (uint64_t)irq_grant, 0, 0, 0, 0);
    if (installed_irq <= 0) fail(144, child);

    long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL
            | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long stack = invoke(SYSCALL_MEMORY_CREATE, CHILD_STACK_BYTES,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long boot_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    long shared_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (code < 0 || stack < 0 || boot_memory < 0 || shared_memory < 0)
        fail(116, child);

    if (invoke(SYSCALL_MEMORY_MAP, code, PARENT_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(117, child);
    for (unsigned i = 0; i < sizeof(child_image); ++i)
        ((volatile unsigned char *)PARENT_CODE_VA)[i] = child_image[i];
    if (invoke(SYSCALL_MEMORY_PROTECT, code, MEMORY_PROT_READ, 0, 0, 0, 0)
        || invoke(SYSCALL_MEMORY_SEAL, code, 0, ZERO_PAGE_SIZE,
               MEMORY_SEAL_EXEC_FINAL | MEMORY_SEAL_NO_WRITE, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               code, child, CHILD_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_EXEC, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, code, 0, 0, 0, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               stack, child, CHILD_STACK_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(118, child);

    if (invoke(SYSCALL_MEMORY_MAP, boot_memory, PARENT_BOOT_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(119, child);
    volatile child_bootstrap_t *child_boot =
        (volatile child_bootstrap_t *)PARENT_BOOT_VA;
    child_boot->magic = CHILD_BOOT_MAGIC;
    child_boot->pio_handle = (uint64_t)installed;
    child_boot->byte = COM2_BYTE;
    child_boot->reserved = 0;
    child_boot->irq_handle = (uint64_t)installed_irq;
    child_boot->irq_gsi = COM2_IRQ;
    child_boot->irq_wait_budget_ns = WAIT_BUDGET_NS;
    child_boot->reserved1 = 0;
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               boot_memory, child, CHILD_BOOT_VA, MEMORY_PROT_READ, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, boot_memory, 0, 0, 0, 0, 0))
        fail(120, child);

    /*
     * 共享页：child 在进入阻塞 WAIT 之前写 stage，父进程看到之后才打开中断源。
     * 这样"等待先到、投递后到"是顺序保证的，而不是靠 sleep 猜。
     * 单 CPU 下父进程只有在 child 让出 CPU 时才会跑，所以看到 stage 基本等于
     * child 已经阻塞在 syscall 里。
     */
    if (invoke(SYSCALL_MEMORY_MAP, shared_memory, PARENT_SHARED_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(132, child);
    volatile child_shared_t *shared = (volatile child_shared_t *)PARENT_SHARED_VA;
    shared->stage = 0;
    shared->sequence = 0;
    shared->gsi = 0;
    shared->reserved = 0;
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               shared_memory, child, CHILD_SHARED_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(133, child);

    zero_experimental_construction_thread_create_request_t thread_request = {
        .size = sizeof(thread_request),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .process = (uint64_t)child,
        .instruction_pointer = CHILD_CODE_VA,
        .stack_pointer = CHILD_STACK_VA + CHILD_STACK_BYTES - 16,
        .stack_base = CHILD_STACK_VA,
        .stack_size = CHILD_STACK_BYTES,
        .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START
            | CAP_RIGHT_CLOSE,
        .initial_argument0 = CHILD_BOOT_VA,
        .initial_argument1 = 0,
    };
    long thread = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_CREATE,
                         (uint64_t)&thread_request, 0, 0, 0, 0, 0);
    if (thread < 0
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_START, thread,
                  0, 0, 0, 0, 0))
        fail(121, child);

    /*
     * 等 child 报"即将进入阻塞 WAIT"，然后由**父进程**打开 COM2 的 THRE 中断。
     * 这一步把"等待先到、投递后到"变成顺序事实：中断源在 child 已经开始等之后才出现。
     */
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) fail(122, child);
    uint64_t stage_deadline = (uint64_t)now + WAIT_BUDGET_NS;
    while (shared->stage != CHILD_STAGE_WAITING) {
        long tick = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (tick < 0 || (uint64_t)tick >= stage_deadline) break;
    }
    if (shared->stage != CHILD_STAGE_WAITING) fail(148, child);

    /* IER bit1 = THRE 中断；THR 为空，UART 立刻拉高自己的中断线。 */
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE, (uint64_t)grant,
               1, 1, 0x02, 0, 0))
        fail(149, child);

    /*
     * 第一轮中断已确认。等 child 报"又进入阻塞等待"，再撤 IRQ 根空间：
     * 撤销必须把正在等待的持有者唤醒成 -EKEYREVOKED（element 的撤销后置条件）。
     */
    long revoke_now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (revoke_now < 0) fail(152, child);
    uint64_t revoke_deadline = (uint64_t)revoke_now + WAIT_BUDGET_NS;
    while (shared->stage != CHILD_STAGE_REVOKE_WAIT) {
        long tick = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (tick < 0 || (uint64_t)tick >= revoke_deadline) break;
    }
    if (shared->stage != CHILD_STAGE_REVOKE_WAIT) fail(153, child);
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE, (uint64_t)irq_space,
               0, 0, 0, 0, 0))
        fail(145, child);

    now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0) fail(122, child);
    zero_experimental_wait_process_wait_descriptor_t wait = {
        .size = sizeof(wait),
        .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
        .deadline_ns = (uint64_t)now + 2 * WAIT_BUDGET_NS,
    };
    if (invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, child,
               (uint64_t)&wait, 0, 0, 0, 0)
        || wait.exit_record.record_size != sizeof(wait.exit_record)
        || wait.exit_record.record_version
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_RECORD_VERSION
        || wait.exit_record.reason
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
        || wait.exit_record.process_identity != inspect.process_identity
        || wait.exit_record.audit_cookie != create.audit_cookie)
        fail(123, child);
    /* child 的退出码直接暴露是第几步失败：31..43 是步骤号，>=0x100 携带 errno。 */
    if (wait.exit_record.status != 0)
        fail(wait.exit_record.status < 0x100
                ? 0x80 + wait.exit_record.status : wait.exit_record.status, child);

    /* 跨进程证人：child 把 DELIVERY_READ 读到的序号/gsi 写回共享页。 */
    if (shared->sequence == 0 || shared->gsi != COM2_IRQ) fail(150, child);
    if (invoke(SYSCALL_MEMORY_UNMAP, shared_memory, 0, 0, 0, 0, 0))
        fail(151, child);

    /* 撤销：撤根连带 leaf。红例只放 leaf，让"撤销确实生效"这条断言失去意义。 */
#ifndef ONES_BAD_EXPECTATION
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE, (uint64_t)space,
               0, 0, 0, 0, 0))
        fail(124, child);
#else
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE, (uint64_t)grant,
               0, 0, 0, 0, 0))
        fail(132, child);
#endif
    zero_experimental_resource_grant_description_t description = {
        .size = sizeof(description),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
    };
    long describe = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_DESCRIBE,
                           (uint64_t)grant, (uint64_t)&description, 0, 0, 0, 0);
    if (describe != -SYSCALL_EKEYREVOKED) {
        /* 0x2xx 表示"没报错但也没失效"，0x3xx 携带实际错误码。 */
        if (describe < 0) fail(0x300 + (uint64_t)(-describe), child);
        fail(0x200 + (uint64_t)describe, child);
    }

    /*
     * IRQ 侧同样按"撤根连带 leaf"验证：撤 IRQ 根空间后，leaf 的 DESCRIBE 必须失效。
     * 撤销后置条件在 IRQ 上还要求已 mask（child 收尾用 ACK_KEEP_MASKED）。
     */
    /* IRQ 根已在 child 等待期间撤掉（见上），这里只核对 leaf 已失效。 */
    zero_experimental_resource_grant_description_t irq_description = {
        .size = sizeof(irq_description),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
    };
    long irq_describe = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_DESCRIBE,
                               (uint64_t)irq_grant, (uint64_t)&irq_description,
                               0, 0, 0, 0);
    if (irq_describe != -SYSCALL_EKEYREVOKED) {
        if (irq_describe < 0) fail(0x310 + (uint64_t)(-irq_describe), child);
        fail(0x210 + (uint64_t)irq_describe, child);
    }

    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)space, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)irq_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)irq_space, 0, 0, 0, 0, 0))
        fail(127, 0);
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
