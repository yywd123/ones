/* COM2 grant 切片的 INERT child：消费已安装的 PIO cap 与 IRQ cap，
   用 UART 自己的中断验证 grant 侧的阻塞 WAIT（A2-c3-2）。

   中断来源是真实的：child 先 ARM（注册处理并 unmask 路由），确认此刻没有投递
   （非阻塞 WAIT 必须 -EAGAIN），再打开 UART 的 THRE 中断（IER bit1）。THR 为空时
   16550 立刻把自己的中断线拉高，内核收到的是设备中断，不是伪造的投递。 */
#include <zero/experimental/clock.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/resource_grant.h>

#define CHILD_BOOT_MAGIC UINT64_C(0x4f4e4553434c4131) /* "ONESCLA1" */
#define CHILD_SHARED_VA UINT64_C(0x4c00000)
#define CHILD_STAGE_WAITING UINT64_C(1)
#define CHILD_STAGE_REVOKE_WAIT UINT64_C(2)

/* 与 probe main 共用的一页：child 报"即将进入等待"，并把投递记录写回去。 */
typedef struct child_shared {
    volatile uint64_t stage;
    volatile uint64_t sequence;
    volatile uint64_t gsi;
    volatile uint64_t reserved;
} child_shared_t;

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
                   uint64_t d) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = 0;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth) : "rcx", "r11", "memory");
    return (long)number;
}

static long pio_write(uint64_t handle, uint64_t offset, uint32_t width,
                      uint32_t value) {
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE, handle, offset,
                  width, value);
}

static long irq_wait(uint64_t handle, const void *request) {
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT, handle,
                  (uint64_t)request, 0, 0);
}

/* 状态码：31..40 是步骤号；syscall 失败时用 0x100 + errno 原样带出实际错误码
   （父进程对 >=0x100 的状态原样上报，所以证据里能直接读到 -EAGAIN/-ETIMEDOUT）。 */
__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused) {
    (void)unused;
    const volatile child_bootstrap_t *boot =
        (const volatile child_bootstrap_t *)boot_va;
    uint64_t status = 30;
    if (!boot || boot->magic != CHILD_BOOT_MAGIC || !boot->pio_handle
            || !boot->irq_handle)
        goto finish;

    /* 中性 8N1、关中断、清 FIFO；不依赖 Kernel 预先初始化 COM2。 */
    status = 31;
    if (pio_write(boot->pio_handle, 3, 1, 0x03)) goto finish;
    status = 32;
    if (pio_write(boot->pio_handle, 1, 1, 0x00)) goto finish;
    status = 33;
    if (pio_write(boot->pio_handle, 2, 1, 0x07)) goto finish;
    status = 34;
    if (pio_write(boot->pio_handle, 0, 1, (uint32_t)boot->byte)) goto finish;

    status = 35;
    long ret = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM,
                      boot->irq_handle, 0, 0, 0);
    if (ret != 0) { status = 0x100 + (uint64_t)(-ret); goto finish; }

    /* 还没有中断源：非阻塞 WAIT 必须立刻说 -EAGAIN，而不是报"已投递"。 */
    zero_experimental_resource_grant_irq_wait_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .flags = ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_WAIT_NONBLOCK,
    };
    status = 36;
    ret = irq_wait(boot->irq_handle, &request);
    if (ret != -SYSCALL_EAGAIN) {
        status = ret < 0 ? 0x100 + (uint64_t)(-ret) : 37;
        goto finish;
    }

    /* 打开 THRE 中断由父进程在确认 child 已进入等待之后完成；child 这里只报告
       "即将开始等"，把中断源的出现顺序钉在等待之后。 */
    child_shared_t *shared = (child_shared_t *)CHILD_SHARED_VA;
    status = 38;
    shared->stage = CHILD_STAGE_WAITING;

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0);
    if (now < 0) { status = 0x100 + (uint64_t)(-now); goto finish; }

    /* 阻塞等待（带期限，避免"没中断就永远挂住"）：醒来必须是 CONDITION → 0。 */
    request.flags = 0;
    request.deadline_ns = (uint64_t)now + boot->irq_wait_budget_ns;
    status = 39;
    ret = irq_wait(boot->irq_handle, &request);
    if (ret != 0) { status = 0x100 + (uint64_t)(-ret); goto finish; }

    /* 投递记录：gsi 与序号都要对得上，才能说明这次唤醒来自这一路 IRQ。 */
    zero_experimental_resource_grant_irq_delivery_t delivery = {
        .size = sizeof(delivery),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
    };
    status = 40;
    ret = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_DELIVERY_READ,
                 boot->irq_handle, (uint64_t)&delivery, sizeof(delivery), 0);
    if (ret != 0) { status = ret < 0 ? 0x100 + (uint64_t)(-ret) : 41; goto finish; }
    status = 42;
    if (delivery.size != sizeof(delivery)
            || delivery.epoch != ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH
            || delivery.sequence == 0 || delivery.gsi != boot->irq_gsi)
        goto finish;
    /* 把读到的记录交给父进程：跨进程证人，不靠 exit code 编码。 */
    shared->sequence = delivery.sequence;
    shared->gsi = delivery.gsi;

    /* 收尾：确认这次投递并保持 masked（撤 grant 的后置条件要求已 mask）。 */
    status = 43;
    ret = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK, boot->irq_handle,
                 delivery.sequence, 0,
                 ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_KEEP_MASKED);
    if (ret != 0) { status = 0x100 + (uint64_t)(-ret); goto finish; }
    /*
     * A2-c3-3：撤销必须唤醒正在阻塞的持有者，否则驱动会一直挂到期限。
     * 这里等的不再是中断，而是父进程撤掉 IRQ 根空间 → 唤醒结果必须是
     * -EKEYREVOKED，不能是 0（假投递）也不能是 -ETIMEDOUT（没人唤醒）。
     */
    status = 44;
    shared->stage = CHILD_STAGE_REVOKE_WAIT;
    now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0);
    if (now < 0) { status = 0x100 + (uint64_t)(-now); goto finish; }
    request.flags = 0;
    request.deadline_ns = (uint64_t)now + boot->irq_wait_budget_ns;
    ret = irq_wait(boot->irq_handle, &request);
    if (ret != -SYSCALL_EKEYREVOKED) {
        status = ret < 0 ? 0x100 + (uint64_t)(-ret) : 45;
        goto finish;
    }
    status = 0;
finish:
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0);
    __builtin_trap();
}
