/*
 * ones PS/2 grant 切片（键鼠同主）：root 从自己的 PIO 根空间切出 i8042 的两个不连续
 * 单字节端口（0x60 数据、0x64 状态），从 IRQ 根空间切出两条 ISA IRQ（键盘 1、
 * 指针 12），四份 leaf 都用 INSTALL 装进驱动进程。
 *
 * 驱动进程是两个线程：键盘线程做控制器初始化（开 AUX、两路中断、扫描与上报），
 * ARM IRQ 1 并阻塞等投递；指针线程等它就绪后 ARM IRQ 12 并阻塞等投递。两个线程
 * 在同一把端口锁内把 i8042 输出缓冲读干，按 status bit5 把字节分给键盘解析器或
 * 三字节鼠标包解析器，事件经 endpoint 交给 client。
 *
 * 驱动进程退出后 root 撤两个根空间，leaf 连带失效。
 * 设备事实来自固件（uACPI 走查），不经过内核；内核只认范围。
 */
#include <stdint.h>
#include <stddef.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/wait.h>
#include <zero/runtime.h>

#include <uacpi/resources.h>

#include "child_image.h"
#include "client_image.h"
#include "event.h"
#include "probe_boot.h"
#include "ps2_discovery.h"

#define CHILD_CODE_VA UINT64_C(0x400000)
#define CHILD_STACK_VA UINT64_C(0x4800000)
#define CHILD_STACK2_VA UINT64_C(0x4900000)
#define CHILD_BOOT_VA UINT64_C(0x4a00000)
#define PARENT_CODE_VA UINT64_C(0x4b00000)
#define PARENT_BOOT_VA UINT64_C(0x4c00000)
/* 两个线程共享的状态页与 probe 记分页：都映射成 RW，由 guest 自己写。 */
#define CHILD_SHARED_VA UINT64_C(0x4d00000)
#define CHILD_PROBE_VA UINT64_C(0x4e00000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)

#define PS2_DATA_PORT UINT64_C(0x60)
#define PS2_STATUS_PORT UINT64_C(0x64)
#define PS2_IRQ UINT64_C(1)
#define PS2_POINTER_IRQ UINT64_C(12)

#define CHILD_AUDIT_COOKIE UINT64_C(0x4f4e455350533249)
#define CLIENT_AUDIT_COOKIE UINT64_C(0x4f4e45535053324a)
/* 事件通道容量：事件按 24 字节 inline 记录传输。 */
#define EVENT_QUEUE_DEPTH 16

/* 驱动线程等投递的预算：QMP 注入每秒一次，给足覆盖启动抖动的时间。 */
#define CHILD_IRQ_WAIT_BUDGET_NS UINT64_C(15000000000)
/* 父进程等待必须大于 child 自己的等待预算（含对侧宽限）。 */
#define WAIT_BUDGET_NS UINT64_C(28000000000)
/* client 收事件的预算：与 driver 的投递预算对齐。 */
#define CLIENT_WAIT_BUDGET_NS UINT64_C(15000000000)

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f)
{
    return zero_syscall6(number, a, b, c, d, e, f);
}

static __attribute__((noreturn)) void fail(uint64_t status, long child)
{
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
    process_exit(status);
}

static long create_grant(long space, uint16_t kind, uint64_t base,
                         uint64_t length, uint64_t rights)
{
    zero_experimental_resource_grant_create_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = kind,
        .base = base,
        .length = length,
        .rights = rights,
    };
    return invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
                  (uint64_t)space, (uint64_t)&request, 0, 0, 0, 0);
}

static long describe(long grant)
{
    zero_experimental_resource_grant_description_t description = {
        .size = sizeof(description),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
    };
    return invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_DESCRIBE,
                  (uint64_t)grant, (uint64_t)&description, 0, 0, 0, 0);
}

/* 撤根之后 leaf 必须失效：0x300 + errno 把实际错误码带出去。 */
static void expect_revoked(long grant, uint64_t step)
{
    long ret = describe(grant);
    if (ret == -SYSCALL_EKEYREVOKED)
        return;
    if (ret < 0)
        fail(0x300 + step * 16 + (uint64_t)(-ret), 0);
    fail(0x200 + step, 0);
}

/* 一个线程的落点：同一入口地址，用 initial_argument1 区分角色。 */
typedef struct launch_thread {
    uint64_t stack_va;
    uint64_t argument1;
} launch_thread_t;

typedef struct launch_plan {
    long process;
    const unsigned char *image;
    unsigned image_size;
    const void *boot;
    unsigned boot_size;
    unsigned thread_count;
    const launch_thread_t *threads;
} launch_plan_t;

/* 建代码/栈/引导页并把进程拉起来：两个 guest 进程共用这一条形状。 */
static void launch_child(const launch_plan_t *plan, uint64_t fail_base)
{
    if (plan->image_size > ZERO_PAGE_SIZE || plan->boot_size > ZERO_PAGE_SIZE)
        fail(fail_base, plan->process);
    long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL
            | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (code < 0)
        fail(fail_base, plan->process);

    if (invoke(SYSCALL_MEMORY_MAP, code, PARENT_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(fail_base + 1, plan->process);
    for (unsigned i = 0; i < plan->image_size; ++i)
        ((volatile unsigned char *)PARENT_CODE_VA)[i] = plan->image[i];
    if (invoke(SYSCALL_MEMORY_PROTECT, code, MEMORY_PROT_READ, 0, 0, 0, 0)
        || invoke(SYSCALL_MEMORY_SEAL, code, 0, ZERO_PAGE_SIZE,
               MEMORY_SEAL_EXEC_FINAL | MEMORY_SEAL_NO_WRITE, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               code, plan->process, CHILD_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_EXEC, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, code, 0, 0, 0, 0, 0))
        fail(fail_base + 2, plan->process);

    /* 每个线程一个栈：栈区间必须已经映射，否则 THREAD_CREATE 直接拒绝。 */
    for (unsigned i = 0; i < plan->thread_count; ++i) {
        long stack = invoke(SYSCALL_MEMORY_CREATE, CHILD_STACK_BYTES,
            CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
        if (stack < 0
            || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
                   stack, plan->process, plan->threads[i].stack_va,
                   MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
            fail(fail_base + 2, plan->process);
    }

    long boot_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (boot_memory < 0
        || invoke(SYSCALL_MEMORY_MAP, boot_memory, PARENT_BOOT_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(fail_base + 3, plan->process);
    for (unsigned i = 0; i < plan->boot_size; ++i)
        ((volatile unsigned char *)PARENT_BOOT_VA)[i] =
            ((const unsigned char *)plan->boot)[i];
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               boot_memory, plan->process, CHILD_BOOT_VA, MEMORY_PROT_READ, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, boot_memory, 0, 0, 0, 0, 0))
        fail(fail_base + 3, plan->process);

    /* 先把所有线程建好，再一起 start：先启动的那个不能抢到"还没建好"的状态。 */
    long threads[2] = {0, 0};
    for (unsigned i = 0; i < plan->thread_count; ++i) {
        zero_experimental_construction_thread_create_request_t request = {
            .size = sizeof(request),
            .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
            .process = (uint64_t)plan->process,
            .instruction_pointer = CHILD_CODE_VA,
            .stack_pointer = plan->threads[i].stack_va + CHILD_STACK_BYTES - 16,
            .stack_base = plan->threads[i].stack_va,
            .stack_size = CHILD_STACK_BYTES,
            .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START
                | CAP_RIGHT_CLOSE,
            .initial_argument0 = CHILD_BOOT_VA,
            .initial_argument1 = plan->threads[i].argument1,
        };
        long thread = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_CREATE,
            (uint64_t)&request, 0, 0, 0, 0, 0);
        if (thread < 0)
            fail(fail_base + 4, plan->process);
        threads[i] = thread;
    }
    for (unsigned i = 0; i < plan->thread_count; ++i)
        if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_START,
                threads[i], 0, 0, 0, 0, 0))
            fail(fail_base + 4, plan->process);
}

/* 等一个 guest 进程退出并核对它确实是那个进程；返回它的退出状态。 */
static uint64_t wait_child_exit(long child, uint64_t identity, uint64_t cookie,
                                uint64_t fail_base)
{
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(fail_base, child);
    zero_experimental_wait_process_wait_descriptor_t wait = {
        .size = sizeof(wait),
        .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
        .deadline_ns = (uint64_t)now + WAIT_BUDGET_NS,
    };
    if (invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, child,
               (uint64_t)&wait, 0, 0, 0, 0)
        || wait.exit_record.record_size != sizeof(wait.exit_record)
        || wait.exit_record.record_version
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_RECORD_VERSION
        || wait.exit_record.reason
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
        || wait.exit_record.process_identity != identity
        || wait.exit_record.audit_cookie != cookie)
        fail(fail_base + 1, child);
    return (uint64_t)wait.exit_record.status;
}

static long create_process(uint64_t quota_domain, uint64_t rights,
                           uint64_t audit_cookie, uint64_t *out_identity)
{
    zero_experimental_construction_process_create_descriptor_t create = {
        .size = sizeof(create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .quota_domain = quota_domain,
        .rights = rights,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = audit_cookie,
    };
    long process = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
        (uint64_t)&create, 0, 0, 0, 0, 0);
    if (process < 0)
        return process;
    zero_experimental_construction_process_inspect_descriptor_t inspect = {
        .size = sizeof(inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT, process,
               (uint64_t)&inspect, 0, 0, 0, 0)
        || inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || inspect.process_identity == 0)
        return -1;
    if (out_identity)
        *out_identity = inspect.process_identity;
    return process;
}

/* 一页 guest 可写的共享内存，映射进目标进程的指定 VA。 */
static long map_shared_page(long process, uint64_t va, uint64_t fail_status)
{
    long memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (memory < 0
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               memory, process, va, MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(fail_status, process);
    return memory;
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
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
        fail(103, 0);

    ones_ps2_discovery_t found;
    int ret = ones_firmware_discover_ps2(fw->handle,
        fw->region_count, fw->rsdp_physical, &found);
    if (ret != 0)
        fail(100 + (uint64_t)(-ret), 0);

    /* QEMU q35 的实际形状：0x60/0x64 各长 1、IRQ 1 为 edge/high。 */
    if (found.keyboard.io_count != 2)
        fail(120, 0);
    uint64_t low = found.keyboard.io[0].base < found.keyboard.io[1].base
        ? found.keyboard.io[0].base : found.keyboard.io[1].base;
    uint64_t high = found.keyboard.io[0].base < found.keyboard.io[1].base
        ? found.keyboard.io[1].base : found.keyboard.io[0].base;
    if (low != PS2_DATA_PORT || high != PS2_STATUS_PORT)
        fail(121, 0);
    if (found.keyboard.io[0].length != 1 || found.keyboard.io[1].length != 1)
        fail(122, 0);
    if (found.keyboard.irq != PS2_IRQ)
        fail(123, 0);
    if (found.keyboard.trigger != UACPI_TRIGGERING_EDGE
            || found.keyboard.polarity != UACPI_POLARITY_ACTIVE_HIGH)
        fail(124, 0);

    /*
     * 指针设备只读事实：存在、没有 IO 窗口（字节走控制器）、IRQ 12 为 edge/high。
     * 形状不符就停在这里——不按猜测定 backend。
     */
    if (!found.mouse.present)
        fail(160, 0);
    if (found.mouse.io_count != 0)
        fail(161, 0);
    if (found.mouse.irq != PS2_POINTER_IRQ)
        fail(162, 0);
    if (found.mouse.trigger != UACPI_TRIGGERING_EDGE
            || found.mouse.polarity != UACPI_POLARITY_ACTIVE_HIGH)
        fail(163, 0);

    /*
     * PIO 根空间：两个端口不连续，所以是两份单字节 leaf，不是一段加宽范围。
     * 加宽成 0x60 长度 5 会把 0x61..0x63 一起拿走，那是扩权不是适配。
     */
    long pio_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, 0, 0, 0, 0, 0);
    if (pio_space < 0)
        fail(102, 0);
    long data_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, PS2_DATA_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (data_grant < 0)
        fail(104, 0);
    /* 负例：同一空间里再要同一字节必须被拒（范围仲裁，不是无脑发句柄）。 */
    if (create_grant(pio_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
            PS2_DATA_PORT, 1, ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK)
        != -SYSCALL_EBUSY)
        fail(105, 0);
    /* 负例：越过根空间上界的范围必须 -ERANGE。 */
    if (create_grant(pio_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
            UINT64_C(0x10000), 1, ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK)
        != -SYSCALL_ERANGE)
        fail(106, 0);
    long status_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, PS2_STATUS_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (status_grant < 0)
        fail(107, 0);
    if (create_grant(pio_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
            PS2_STATUS_PORT, 1, ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK)
        != -SYSCALL_EBUSY)
        fail(108, 0);
    /* 两份 leaf 是分开的句柄：状态端口不该被数据端口的写入权覆盖。 */
    if (data_grant == status_grant)
        fail(109, 0);

    /*
     * IRQ 根空间：两条 leaf（键盘 1、指针 12）分别 CREATE，装进同一个驱动进程。
     * 每份 grant 只表达一段 IRQ 范围；第二路不是"加宽第一路"。
     */
    long irq_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, 0, 0, 0, 0, 0);
    if (irq_space < 0)
        fail(141, 0);
    long irq_grant = create_grant(irq_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, PS2_IRQ, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK);
    if (irq_grant < 0)
        fail(142, 0);
    if (create_grant(irq_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ,
            PS2_IRQ, 1, ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK)
        != -SYSCALL_EBUSY)
        fail(143, 0);
    long pointer_irq_grant = create_grant(irq_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, PS2_POINTER_IRQ, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK);
    if (pointer_irq_grant < 0)
        fail(145, 0);
    /* 第二路也走同一套仲裁：重复要 IRQ 12 必须是 -EBUSY，不是又发一份。 */
    if (create_grant(irq_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ,
            PS2_POINTER_IRQ, 1, ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK)
        != -SYSCALL_EBUSY)
        fail(146, 0);
    if (pointer_irq_grant == irq_grant)
        fail(147, 0);

    uint64_t process_rights
        = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
        | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE
        | CAP_RIGHT_CLOSE;
    uint64_t child_identity = 0, client_identity = 0;
    long child = create_process(facts.root_quota_domain, process_rights,
        CHILD_AUDIT_COOKIE, &child_identity);
    if (child < 0)
        fail(110, 0);

    /* 四份 leaf 各自 INSTALL：句柄号写进 child 的 boot 结构。 */
    long data_handle = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_INSTALL,
        (uint64_t)child, (uint64_t)data_grant, 0, 0, 0, 0);
    if (data_handle <= 0)
        fail(111, child);
    long status_handle = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_INSTALL,
        (uint64_t)child, (uint64_t)status_grant, 0, 0, 0, 0);
    if (status_handle <= 0)
        fail(112, child);
    long irq_handle = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_INSTALL,
        (uint64_t)child, (uint64_t)irq_grant, 0, 0, 0, 0);
    if (irq_handle <= 0)
        fail(113, child);
    /*
     * 同一进程多份 grant：第二个等待者只有在同一个 slot 上才会 -EBUSY，
     * 不同 slot（IRQ 12）必须装成功。
     */
    long pointer_irq_handle =
        invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_INSTALL,
            (uint64_t)child, (uint64_t)pointer_irq_grant, 0, 0, 0, 0);
    if (pointer_irq_handle <= 0)
        fail(114, child);
    if (pointer_irq_handle == irq_handle)
        fail(115, child);

    /* 两个线程共享的状态页 + probe 记分页（都由 guest 自己写）。 */
    (void)map_shared_page(child, CHILD_SHARED_VA, 116);
    (void)map_shared_page(child, CHILD_PROBE_VA, 117);

    /*
     * 事件出口：driver 发、client 收。root 只做组合：它建 endpoint，
     * 给两个进程各派生一份衰减后的 cap，自己不保留 SEND/RECEIVE。
     */
    zero_experimental_endpoint_create_descriptor_t endpoint_create = {
        .size = sizeof(endpoint_create),
        .version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
        .queue_depth = EVENT_QUEUE_DEPTH,
        .maximum_inline_bytes = sizeof(ones_ps2_event_t),
        .maximum_queued_inline_bytes = EVENT_QUEUE_DEPTH * sizeof(ones_ps2_event_t),
        .rights = ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND
            | ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE
            | ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SHUTDOWN
            | CAP_RIGHT_DUPLICATE | CAP_RIGHT_CLOSE,
        .capability_flags = CAP_ENTRY_DELEGATABLE,
        .quota_domain = facts.root_quota_domain,
        .lifetime_owner_process = 0,
    };
    long endpoint = invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_CREATE,
        (uint64_t)&endpoint_create, 0, 0, 0, 0, 0);
    if (endpoint < 0)
        fail(150, child);

    long client = create_process(facts.root_quota_domain, process_rights,
        CLIENT_AUDIT_COOKIE, &client_identity);
    if (client < 0)
        fail(151, child);

    long driver_event = invoke(SYSCALL_CAP_DERIVE, endpoint, child,
        ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND | CAP_RIGHT_CLOSE, 0, 0, 0);
    long client_event = invoke(SYSCALL_CAP_DERIVE, endpoint, client,
        ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE | CAP_RIGHT_CLOSE, 0, 0, 0);
    if (driver_event < 0 || client_event < 0)
        fail(153, child);

    ps2_probe_driver_boot_t driver_boot = {
        .driver = {
            .magic = ONES_PS2_DRIVER_BOOT_MAGIC,
            .data_handle = (uint64_t)data_handle,
            .status_handle = (uint64_t)status_handle,
            .irq_handle = (uint64_t)irq_handle,
            .pointer_irq_handle = (uint64_t)pointer_irq_handle,
            .data_port = PS2_DATA_PORT,
            .status_port = PS2_STATUS_PORT,
            .wait_budget_ns = CHILD_IRQ_WAIT_BUDGET_NS,
            .shared_va = CHILD_SHARED_VA,
        },
        .event_handle = (uint64_t)driver_event,
        .probe_va = CHILD_PROBE_VA,
    };
    launch_thread_t driver_threads[2] = {
        /* 键盘角色先起：它负责控制器初始化，指针角色等它就绪。 */
        { .stack_va = CHILD_STACK_VA, .argument1 = ONES_PS2_ROLE_KEYBOARD },
        { .stack_va = CHILD_STACK2_VA, .argument1 = ONES_PS2_ROLE_POINTER },
    };
    launch_plan_t driver_plan = {
        .process = child,
        .image = child_image,
        .image_size = sizeof(child_image),
        .boot = &driver_boot,
        .boot_size = sizeof(driver_boot),
        .thread_count = 2,
        .threads = driver_threads,
    };
    launch_child(&driver_plan, 164);

    ps2_probe_client_boot_t client_boot = {
        .magic = PS2_PROBE_CLIENT_BOOT_MAGIC,
        .event_handle = (uint64_t)client_event,
        .expected_code = 0x1c,
        .wait_budget_ns = CLIENT_WAIT_BUDGET_NS,
        .require_pointer = 1,
        /* --send-mouse 8,0：客户端要看到解析出的 dx 正好是 8。 */
        .expected_dx = 8,
    };
    launch_thread_t client_threads[1] = {
        { .stack_va = CHILD_STACK_VA, .argument1 = 0 },
    };
    launch_plan_t client_plan = {
        .process = client,
        .image = client_image,
        .image_size = sizeof(client_image),
        .boot = &client_boot,
        .boot_size = sizeof(client_boot),
        .thread_count = 1,
        .threads = client_threads,
    };
    launch_child(&client_plan, 170);

    /*
     * guest 状态码原样上抛：driver 40..43/60..79/82..84/100+ 见 driver.c，
     * client 70 = 一条事件都没有，72 = 只有 press，73 = 只收到别的键，
     * 76 = 有指针事件但位移恒为 0。
     * 60/65 与 82/83 是两侧各自的失败：键盘侧没投递/没配出按键，指针侧没投递/没移动。
     */
    uint64_t driver_status = wait_child_exit(child, child_identity,
        CHILD_AUDIT_COOKIE, 180);
    if (driver_status != 0)
        fail(driver_status, child);

    /*
     * 驱动已经退出，root 关掉发送侧：客户端必须从通道上看到关闭而正常收尾，
     * 而不是靠自己的 deadline 超时。这是"事件源消失对客户端可见"的证人。
     */
    if (invoke(ZERO_EXPERIMENTAL_ENDPOINT_SYSCALL_SHUTDOWN, endpoint,
            ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND, 0, 0, 0, 0))
        fail(126, child);
    uint64_t client_status = wait_child_exit(client, client_identity,
        CLIENT_AUDIT_COOKIE, 182);
    if (client_status != 0)
        fail(client_status, client);

    /*
     * 撤销的判据是"撤根之后子 leaf 失效"，不是"RELEASE 返回 0"。
     * driver 退出时端口没有留租约、两路 IRQ 都用 ACK_REARM 收尾，后置条件成立。
     */
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE,
               (uint64_t)pio_space, 0, 0, 0, 0, 0))
        fail(119, child);
    expect_revoked(data_grant, 1);
    expect_revoked(status_grant, 2);
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE,
               (uint64_t)irq_space, 0, 0, 0, 0, 0))
        fail(144, child);
    expect_revoked(irq_grant, 3);
    expect_revoked(pointer_irq_grant, 4);

    if (invoke(SYSCALL_CAP_CLOSE, endpoint, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)data_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)status_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)irq_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)pointer_irq_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)pio_space, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)irq_space, 0, 0, 0, 0, 0))
        fail(128, 0);

    static const char message[] =
        "ones: PS/2 keyboard + pointer over resource grants; both IRQ leaves "
        "delivered press+release and pointer movement\n";
    (void)invoke(SYSCALL_DEBUG_WRITE, (uint64_t)message,
        sizeof(message) - 1, 0, 0, 0, 0);
    (void)invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
