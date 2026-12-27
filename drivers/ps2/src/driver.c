#include "driver.h"

#include <zero/abi.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/resource_grant.h>

#include "controller.h"
#include "ps2_capability.h"

/* 有投递却没字节：初始化期间被锁存的边沿，有界重试后仍不行才算失败。 */
#define ONES_PS2_MAX_SPURIOUS 8u
/* 一次投递最多读走的字节数；给足前缀 + 成对按键 + 一个鼠标包，又不无限循环。 */
/*
 * 一次投递最多读多少字节。8 太小：连续移动会一次排进几十字节，剩下的留在
 * i8042 里而边沿已经用掉，设备就永久停住（面板里实测 mv 停在 15 不再涨）。
 * 127 是"imm8 里最大又不改变指令长度"的取值——子进程映像正好卡在 4096 这一页。
 */
#define ONES_PS2_MAX_BYTES_PER_DELIVERY 127u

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

static void port_lock(volatile uint32_t *lock)
{
    while (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        /* 单核上持锁方需要被调度回来才能释放，所以自旋里不能占满时间片。 */
        (void)invoke(SYSCALL_THREAD_YIELD, 0, 0, 0, 0, 0, 0);
    }
}

static void port_unlock(volatile uint32_t *lock)
{
    __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
}

/*
 * 锁内读干控制器输出缓冲，按 status bit5 分发：AUX 字节进指针包解析器，
 * 其余进键盘解析器。返回读到的字节数；-1 = 端口失败；-2 = 字节数超限。
 *
 * 一次投递必须把缓冲读干：edge IRQ 下只读一个字节会让队列常非空、IRQ 线
 * 常高，之后再没有新边沿（实测卡在配不出完整按键/包）。
 */
static int drain_port(ones_ps2_driver_shared_t *shared,
        const ones_ps2_driver_client_t *client)
{
    int drained = 0;
    for (;;) {
        if (drained >= (int)ONES_PS2_MAX_BYTES_PER_DELIVERY)
            return -2;
        uint8_t byte = 0;
        int aux = 0;
        int queued = ones_ps2_take(&shared->controller, &byte, &aux);
        if (queued < 0)
            return -1;
        if (queued == 0)
            return drained;
        if (aux)
            (void)ones_ps2_pointer_byte(&shared->pointer, byte, client->sink,
                client->context);
        else
            (void)ones_ps2_keyboard_byte(&shared->keyboard, byte, client->sink,
                client->context);
        drained++;
    }
}

static int ack(uint64_t handle, uint64_t sequence, uint32_t flags)
{
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK, handle,
        sequence, 0, flags, 0, 0) == 0 ? 0 : -1;
}

/* 键盘角色：初始化控制器（打开 AUX + 两路中断 + 扫描 + 上报）并排空。 */
static int initialize(ones_ps2_driver_shared_t *shared,
        const ones_ps2_driver_boot_t *boot)
{
    shared->io_context = (ones_ps2_capability_io_t) {
        .data_handle = boot->data_handle,
        .status_handle = boot->status_handle,
        .data_port = (uint16_t)boot->data_port,
        .status_port = (uint16_t)boot->status_port,
    };
    ones_ps2_capability_ops(&shared->io_context, &shared->io);
    /* 控制器与两个事件源的状态表连成一段：一次清零，别让上一代残留进来。 */
    __builtin_memset(&shared->controller, 0,
        (uintptr_t)&shared->pointer + sizeof(shared->pointer)
            - (uintptr_t)&shared->controller);

    int ret = ones_ps2_controller_init(&shared->controller, &shared->io,
        ONES_PS2_TARGET_KEYBOARD | ONES_PS2_TARGET_POINTER);
    if (ret != 0)
        return ret;
    /* 先排空：后面读到的字节才是"这次投递"带来的。 */
    return ones_ps2_flush(&shared->controller) == 0 ? 0 : -15;
}

/* 指针角色等键盘角色把控制器打开：AUX 上报与中断没开之前不碰端口。 */
static int wait_initialized(ones_ps2_driver_shared_t *shared, uint64_t deadline)
{
    for (;;) {
        uint32_t state = __atomic_load_n(&shared->init_state, __ATOMIC_ACQUIRE);
        if (state == 1)
            return 0;
        if (state == 2) {
            int64_t status = shared->init_status;
            return status >= 0 ? -1 : (int)status;
        }
        long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (now < 0)
            return -2;
        if ((uint64_t)now >= deadline)
            return -3;
        (void)invoke(SYSCALL_THREAD_YIELD, 0, 0, 0, 0, 0, 0);
    }
}

/*
 * 退出码（root 原样上报，所以 evidence 里能直接读到）：
 *   40  boot 结构不符            41 排空失败           42 时钟失败
 *   43  ARM 失败                 60 键盘侧一次投递都没有  61 该路 IRQ 已失效/被撤销
 *   62/72..75  投递记录形状不符   63 端口读写失败        64 连续空投递超限
 *   65  键盘有投递但没有期望的 press+release             66..68 ACK 失败
 *   70  单次投递字节超限          76 投递到了但记录读不出（Kernel 侧边界）
 *   77  读记录 -EAGAIN 且此刻确实没有投递
 *   82 指针侧一次投递都没有       83 指针有投递但没有移动事件
 *   84  控制器没在预算内就绪     100+ 控制器初始化失败（100 + (-ret)）
 *   0x200 + errno  WAIT/读投递返回了未归类的错误（原样带出，别只报"这一步失败"）
 */
uint64_t ones_ps2_driver_thread(const ones_ps2_driver_boot_t *boot,
        const ones_ps2_driver_client_t *client, uint32_t role)
{
    /*
     * boot 形状核对：magic、共享页、本角色的 IRQ。端口与句柄的合法性不在这里
     * 复查——capability 适配层对未知端口/无效句柄直接失败，重复一遍只是冗余。
     */
    if (!boot || !client || !client->done || boot->magic != ONES_PS2_DRIVER_BOOT_MAGIC
            || role >= ONES_PS2_ROLE_COUNT || boot->shared_va == 0
            || boot->wait_budget_ns == 0)
        return 40;

    uint64_t irq = role == ONES_PS2_ROLE_KEYBOARD
        ? boot->irq_handle : boot->pointer_irq_handle;
    if (irq == 0)
        return 40;

    ones_ps2_driver_shared_t *shared =
        (ones_ps2_driver_shared_t *)(uintptr_t)boot->shared_va;

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        return 42;
    uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;

    if (role == ONES_PS2_ROLE_KEYBOARD) {
        int ret = initialize(shared, boot);
        /* 先写结果再发布状态：等待方读到 init_state == 2 时必须能读到 init_status。 */
        shared->init_status = ret;
        __atomic_store_n(&shared->init_state, ret == 0 ? 1u : 2u,
            __ATOMIC_RELEASE);
        if (ret != 0)
            return ret == -15 ? 41 : 100 + (uint64_t)(-ret);
    } else {
        int ret = wait_initialized(shared, deadline);
        if (ret == -2)
            return 42;
        if (ret == -3)
            return 84;
        if (ret != 0)
            return 100 + (uint64_t)(-ret);
    }

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM,
            irq, 0, 0, 0, 0, 0) != 0)
        return 43;

    unsigned spurious = 0;
    int saw_delivery = 0;
    for (;;) {
        /*
         * 完成判据是两侧都被满足，而它只取决于共享状态，所以哪个线程醒着都能判：
         * 这正是必要的——i8042 的输出缓冲不为键鼠分道，指针线程被 IRQ 12 唤醒时
         * 会顺手把键盘字节也读出来，键盘线程自己可能一次投递都等不到。
         */
        if (client->done(client->context, ONES_PS2_ROLE_KEYBOARD)
                && client->done(client->context, ONES_PS2_ROLE_POINTER))
            return 0;

        long clock = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (clock < 0)
            return 42;
        if ((uint64_t)clock >= deadline) {
            /* 预算用尽：报"缺的是哪一侧"，键盘侧优先。 */
            if (!client->done(client->context, ONES_PS2_ROLE_KEYBOARD))
                return saw_delivery ? 65 : 60;
            return saw_delivery ? 83 : 82;
        }

        zero_experimental_resource_grant_irq_wait_request_t request;
        __builtin_memset(&request, 0, sizeof(request));
        request.size = sizeof(request);
        request.epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH;
        request.deadline_ns = deadline;
        long waited = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT,
            irq, (uint64_t)&request, 0, 0, 0, 0);
        if (waited == -SYSCALL_ETIMEDOUT) {
            /* 回到循环顶部：要么只是到了预算，要么另一侧此刻已经满足。 */
            continue;
        }
        /* 0x200 + errno：把 WAIT 的真实错误码带出去，别只报"这一步失败"。 */
        if (waited != 0)
            return waited < 0 ? 0x200 + (uint64_t)(-waited) : 61;

        zero_experimental_resource_grant_irq_delivery_t delivery;
        __builtin_memset(&delivery, 0, sizeof(delivery));
        /* grant 侧 DELIVERY_READ 成功时返回 0（不是字节数），记录形状按字段核。 */
        long read = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_DELIVERY_READ,
            irq, (uint64_t)&delivery, sizeof(delivery), 0, 0, 0);
        if (read != 0) {
            /*
             * 这里的 -EAGAIN 只表示"这次投递的序号已经被用过了"：grant 的 ACK 把
             * sequence 归零却没有推进 last_read 会让同一 grant 的第二次投递读不出来
             * （Kernel 侧边界）。用非阻塞 WAIT 复核，把"有投递但记录读不出"（76）与
             * "没有投递"（77）分成两个退出码，而不是混成一个失败。
             */
            zero_experimental_resource_grant_irq_wait_request_t probe = {
                .size = sizeof(probe),
                .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
                .flags = ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_WAIT_NONBLOCK,
            };
            long again = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT,
                irq, (uint64_t)&probe, 0, 0, 0, 0);
            if (again == 0) return 76;
            if (again == -SYSCALL_EAGAIN) return 77;
            return again < 0 ? 0x200 + (uint64_t)(-again) : 78;
        }
        if (delivery.size != sizeof(delivery)) return 72;
        if (delivery.epoch != ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH) return 73;
        if (delivery.flags != 0) return 74;
        if (delivery.sequence == 0) return 75;

        port_lock(&shared->lock);
        int drained = drain_port(shared, client);
        port_unlock(&shared->lock);
        /* -1 = 端口失败（63），-2 = 单次投递字节超限（70）。 */
        if (drained < 0)
            return drained == -1 ? 63 : 70;

        if (drained == 0) {
            /* 有投递无字节：锁存的旧边沿。ACK+REARM 后继续等，次数有界。 */
            if (++spurious > ONES_PS2_MAX_SPURIOUS)
                return 64;
            if (ack(irq, delivery.sequence,
                    ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM) != 0)
                return 66;
            continue;
        }
        spurious = 0;
        /* 只有"这次投递真的带来了字节"才算看到投递：锁存边沿不算。 */
        saw_delivery = 1;
        if (ack(irq, delivery.sequence,
                ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM) != 0)
            return 67;
        /* 完成判据在下一轮开头看：这一轮已经把事件交付给 sink 了。 */
    }
}
