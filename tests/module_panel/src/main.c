/* 真第三方库的端到端证人：模块从 bundle 尾部取出、装进独立进程、在 ring 3 里
 * 用 os-terminal 渲染到一块共享缓冲区；root 再把这块缓冲区贴到真实显存上。
 *
 * 分工是按 authority 来的：root 持有固件窗口/MMIO 授权去把显存映射进来，
 * 模块只拿到一块自己进程内的可写内存，不认识设备。
 */
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/wait.h>
#include <zero/runtime.h>

#include "bundle_member.h"
#include "ps2_capability.h"
#include "serial.h"
#include "elf_loader.h"

#define MODULE_STACK_VA UINT64_C(0x1000000)
#define MODULE_STACK_BYTES (16 * ZERO_PAGE_SIZE)
#define MODULE_EXPECTED_STATUS UINT64_C(0x5a)
#define WAIT_BUDGET_NS UINT64_C(5000000000)

/* 模块看到的终端画布：root 建一个内存对象，映射给它，也映射给自己。 */
#define TERM_VA UINT64_C(0x30000000)
/* 画布覆盖整个屏幕：面板就是"能打字的全屏终端"，不缩在一个角落里。 */
/* 库按字体单元格排版，最后一行可能压到边界外；画布比屏幕多留 8 行。 */

/* 显存：ECAM 与 framebuffer 两段 VA，互不重叠。 */
#define ECAM_VA UINT64_C(0x40000000)
#define ECAM_MAP_BYTES UINT64_C(0x200000)
#define FB_VA UINT64_C(0x60000000)
#define FB_BAR_BYTES UINT64_C(0x1000000)
#define DISPI_PORT UINT64_C(0x1ce)
#define DISPI_GRANT_BYTES UINT64_C(4)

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

static long mmio_map(long grant, uint64_t offset, uint64_t length,
                     uint64_t target, uint64_t protections)
{
    zero_experimental_resource_grant_mmio_map_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .flags = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_MAP_FIXED_NOREPLACE,
        .offset = offset,
        .length = length,
        .target_virtual_address = target,
        .protections = protections,
    };
    return invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_MMIO_MAP,
                  (uint64_t)grant, (uint64_t)&request, 0, 0, 0, 0);
}

static long pio_read(long handle, uint64_t offset, uint32_t width)
{
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_READ, (uint64_t)handle,
                  offset, width, 0, 0, 0);
}

static long pio_write(long handle, uint64_t offset, uint32_t width,
                      uint32_t value)
{
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE, (uint64_t)handle,
                  offset, width, value, 0, 0);
}

static long dispi_read_word(long grant, uint16_t index)
{
    if (pio_write(grant, 0, 2, index) != 0)
        return -1;
    return pio_read(grant, 1, 2);
}

static long dispi_read_byte_pair(long grant, uint16_t index)
{
    if (pio_write(grant, 0, 1, index) != 0)
        return -1;
    long low = pio_read(grant, 1, 1);
    if (low < 0)
        return -1;
    long high = pio_read(grant, 2, 1);
    if (high < 0)
        return -1;
    return (low & 0xff) | ((high & 0xff) << 8);
}

/* 拿显存：固件窗口 → ECAM → Bochs VGA BAR0 → MMIO 授权 → 映射到 FB_VA。 */
static uint64_t map_framebuffer(uint64_t bootstrap, long pio_space,
                                uint32_t *out_width, uint32_t *out_height,
                                uint32_t *out_bytes_per_pixel)
{
    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find((const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle)
        fail(201, 0);
    uint64_t window = 0;
    if (zero_experimental_pci_window_open(fw->handle, 0, &window) != 0 || !window)
        fail(202, 0);
    zero_experimental_pci_window_descriptor_t descriptor;
    if (zero_experimental_pci_window_describe(window, &descriptor)
            != (int64_t)sizeof(descriptor)
            || descriptor.size != sizeof(descriptor)
            || descriptor.length < ECAM_MAP_BYTES)
        fail(203, 0);
    if (zero_experimental_pci_window_map(window, 0, ECAM_MAP_BYTES, ECAM_VA) != 0)
        fail(204, 0);

    volatile uint32_t *ecam = (volatile uint32_t *)(uintptr_t)ECAM_VA;
    int32_t vga_device = -1;
    for (uint32_t device = 0; device < 32; device++) {
        uint32_t id = ecam[(uint64_t)device * 0x8000 / 4];
        if ((uint16_t)(id & 0xffff) != 0x1234 || (uint16_t)(id >> 16) != 0x1111)
            continue;
        uint32_t class_rev = ecam[(uint64_t)device * 0x8000 / 4 + 2];
        if ((class_rev >> 24) != 0x03)
            continue;
        vga_device = (int32_t)device;
        break;
    }
    if (vga_device < 0)
        fail(205, 0);
    uint32_t bar0 = ecam[(uint64_t)vga_device * 0x8000 / 4 + 4];
    uint32_t bar1 = ecam[(uint64_t)vga_device * 0x8000 / 4 + 5];
    if (bar0 == 0 || bar0 == 0xffffffffu || (bar0 & 1))
        fail(206, 0);
    uint64_t bar_base = bar0 & ~UINT64_C(0xf);
    if (((bar0 >> 1) & 3) == 2) {
        if (bar1 == 0 || bar1 == 0xffffffffu)
            fail(206, 0);
        bar_base |= (uint64_t)bar1 << 32;
    }
    if (bar_base == 0 || (bar_base & (ZERO_PAGE_SIZE - 1)))
        fail(207, 0);
    if (zero_experimental_pci_window_unmap(window, ECAM_VA, ECAM_MAP_BYTES) != 0)
        fail(208, 0);
    if (invoke(SYSCALL_CAP_CLOSE, window, 0, 0, 0, 0, 0))
        fail(208, 0);

    /* DISPI：真实显示模式。PIO space 由调用方持有，这里只派生 grant。 */
    long dispi_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, DISPI_PORT,
        DISPI_GRANT_BYTES, ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (dispi_grant < 0)
        fail(211, 0);
    uint64_t dispi_width = 2;
    long id = dispi_read_word(dispi_grant, 0);
    if (id < 0)
        fail(212, 0);
    if ((id & 0xfff0) != 0xb0c0) {
        dispi_width = 1;
        id = dispi_read_byte_pair(dispi_grant, 0);
        if (id < 0 || (id & 0xfff0) != 0xb0c0)
            fail(212, 0);
    }
    long xres = dispi_width == 2 ? dispi_read_word(dispi_grant, 1)
        : dispi_read_byte_pair(dispi_grant, 1);
    long yres = dispi_width == 2 ? dispi_read_word(dispi_grant, 2)
        : dispi_read_byte_pair(dispi_grant, 2);
    long bits = dispi_width == 2 ? dispi_read_word(dispi_grant, 3)
        : dispi_read_byte_pair(dispi_grant, 3);
    long enabled = dispi_width == 2 ? dispi_read_word(dispi_grant, 4)
        : dispi_read_byte_pair(dispi_grant, 4);
    if (xres < 320 || xres > 4096 || yres < 200 || yres > 2304
            || bits != 32 || enabled < 0 || (enabled & 1) == 0)
        fail(213, 0);
    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)dispi_grant, 0, 0, 0, 0, 0))
        fail(214, 0);

    /* MMIO：只申请真正要写的那一段显存。 */
    uint64_t pitch = (uint64_t)xres * 4u;
    uint64_t fb_bytes = pitch * (uint64_t)yres;
    uint64_t fb_length = (fb_bytes + ZERO_PAGE_SIZE - 1) & ~(ZERO_PAGE_SIZE - 1);
    if (fb_length == 0 || fb_length > FB_BAR_BYTES)
        fail(215, 0);
    long mmio_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO, 0, 0, 0, 0, 0);
    if (mmio_space < 0)
        fail(216, 0);
    long fb_grant = create_grant(mmio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO, bar_base, fb_length,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK);
    if (fb_grant < 0)
        fail(217, 0);
    if (mmio_map(fb_grant, 0, fb_length, FB_VA,
            ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ
                | ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_WRITE) != 0)
        fail(218, 0);

    *out_width = (uint32_t)xres;
    *out_height = (uint32_t)yres;
    *out_bytes_per_pixel = 4;
    return FB_VA;
}

#define POLL_NS UINT64_C(5000000)
#define IDLE_EXIT_NS UINT64_C(3000000000)
#define RUN_LIMIT_NS UINT64_C(40000000000)
#define COM2_PORT UINT64_C(0x2f8)
#define LOG_CAPACITY 2048u
#define PS2_DATA_PORT UINT64_C(0x60)
#define PS2_STATUS_PORT UINT64_C(0x64)
#define RING_CAPACITY 256u

/*
 * root 与模块共享的一页：按键字节从 root 流进模块，stop 从 root 流向模块。
 * 环形缓冲满了就丢字节 —— 按键不是可靠通道，掉一个字节比卡住好。
 */
typedef struct {
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile uint32_t stop;
    volatile uint32_t dirty;
    volatile uint32_t forwarded;   /* root 观测：累计转发字节 */
    volatile uint32_t polls;       /* root 观测：i8042 轮询次数 */
    volatile uint32_t uptime_ms;   /* root 观测：面板启动以来的毫秒 */
    volatile uint32_t log_head;    /* 模块写的日志环形缓冲 */
    volatile uint32_t log_tail;
    uint8_t data[RING_CAPACITY];
    char log[LOG_CAPACITY];
} panel_control_t;

static void ring_push(panel_control_t *control, uint8_t byte)
{
    uint32_t head = control->head;
    control->data[head % RING_CAPACITY] = byte;
    __atomic_store_n(&control->head, head + 1, __ATOMIC_RELEASE);
}

/* 模块不能自己开串口（capability 不跨进程送），它把日志写进共享页，root 负责倒出去。 */
static void drain_log(panel_control_t *control, ones_serial_t *serial)
{
    char chunk[64];
    uint32_t tail = control->log_tail;
    uint32_t head = __atomic_load_n(&control->log_head, __ATOMIC_ACQUIRE);
    while (tail != head) {
        unsigned used = 0;
        while (tail != head && used < sizeof(chunk)) {
            chunk[used++] = control->log[tail % LOG_CAPACITY];
            tail++;
        }
        ones_serial_write(serial, chunk, used);
    }
    __atomic_store_n(&control->log_tail, tail, __ATOMIC_RELEASE);
}

static void blit(const volatile uint32_t *canvas, volatile uint32_t *screen,
                 uint32_t width, uint32_t height, uint64_t pitch)
{
    for (uint32_t row = 0; row < height; row++)
        for (uint32_t column = 0; column < width; column++)
            screen[(uint64_t)row * (pitch / 4u) + column] =
                canvas[(uint64_t)row * (pitch / 4u) + column];
}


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
        fail(102, 0);

    long pio_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, 0, 0, 0, 0, 0);
    if (pio_space < 0)
        fail(0x180u + (uint64_t)(-pio_space), 0);
    long com2_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, COM2_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (com2_grant < 0)
        fail(0x240u + (uint64_t)(-com2_grant), 0);
    ones_serial_t log;
    ones_serial_bind(&log, com2_grant);
    ones_serial_write(&log, "panel: log on com2\n", 20);

    uint32_t screen_width = 0, screen_height = 0, screen_bpp = 0;
    uint64_t fb_base = map_framebuffer(bootstrap, pio_space, &screen_width,
                                       &screen_height, &screen_bpp);
    ones_serial_write(&log, "panel: fb=", 10);
    ones_serial_write_hex(&log, fb_base, 9);
    ones_serial_write(&log, " w=", 3);
    ones_serial_write_dec(&log, screen_width);
    ones_serial_write(&log, " h=", 3);
    ones_serial_write_dec(&log, screen_height);
    ones_serial_write(&log, "\n", 1);
    uint64_t pitch = (uint64_t)screen_width * 4u;
    uint64_t canvas_bytes = pitch * screen_height + pitch * 8u;
    canvas_bytes = (canvas_bytes + ZERO_PAGE_SIZE - 1) & ~(uint64_t)(ZERO_PAGE_SIZE - 1);
    uint64_t control_va = TERM_VA + canvas_bytes;

    /* 画布 + 控制页：一个内存对象，root 和模块各映射一份。 */
    long canvas = invoke(SYSCALL_MEMORY_CREATE, canvas_bytes + ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (canvas < 0)
        fail(220, 0);
    if (invoke(SYSCALL_MEMORY_MAP, (uint64_t)canvas, TERM_VA,
            MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(221, 0);
    panel_control_t *control = (panel_control_t *)(uintptr_t)control_va;
    __builtin_memset(control, 0, sizeof(*control));

    /* PS/2：复用同一个 PIO space，只派生键盘需要的两段。 */
    long data_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, PS2_DATA_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (data_grant < 0)
        fail(0x1a0u + (uint64_t)(-data_grant), 0);
    long status_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, PS2_STATUS_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (status_grant < 0)
        fail(0x1c0u + (uint64_t)(-status_grant), 0);

    ones_ps2_capability_io_t io_context = {
        .data_handle = (uint64_t)data_grant,
        .status_handle = (uint64_t)status_grant,
        .data_port = (uint16_t)PS2_DATA_PORT,
        .status_port = (uint16_t)PS2_STATUS_PORT,
    };
    ones_ps2_io_ops_t io;
    ones_ps2_capability_ops(&io_context, &io);
    ones_ps2_controller_t controller;
    int init = ones_ps2_controller_init(&controller, &io, ONES_PS2_TARGET_KEYBOARD);
    if (init != 0)
        fail(0x1e0u + (uint64_t)(-init), 0);
    if (ones_ps2_flush(&controller) != 0)
        fail(0x200u, 0);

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
        .audit_cookie = 0x50414e454cULL,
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
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               (uint64_t)canvas, (uint64_t)process, TERM_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(222, process);

    zero_experimental_construction_thread_create_request_t thread = {
        .size = sizeof(thread),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .process = (uint64_t)process,
        .instruction_pointer = entry,
        .stack_pointer = MODULE_STACK_VA + MODULE_STACK_BYTES - 16,
        .stack_base = MODULE_STACK_VA,
        .stack_size = MODULE_STACK_BYTES,
        .initial_argument0 = ((uint64_t)screen_width << 32) | screen_height,
        .initial_argument1 = control_va,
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

    /*
     * 主循环：轮询 i8042 输出缓冲（不开中断），原样转发键盘字节给模块。
     * 键盘解码、行编辑、重画全在模块里；root 只负责\"把字节搬到共享页\"和\"贴屏\"。
     */
    volatile uint32_t *canvas_pixels = (volatile uint32_t *)(uintptr_t)TERM_VA;
    volatile uint32_t *screen = (volatile uint32_t *)(uintptr_t)fb_base;
    for (uint64_t i = 0; i < (uint64_t)screen_width * screen_height; i++)
        screen[i] = 0;
    uint64_t started = (uint64_t)invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    uint64_t last_input = 0;
    unsigned forwarded = 0;
    unsigned polls = 0;
    for (;;) {
        unsigned taken_now = 0;
        polls++;
        __atomic_store_n(&control->forwarded, forwarded, __ATOMIC_RELEASE);
        __atomic_store_n(&control->polls, polls, __ATOMIC_RELEASE);
        __atomic_store_n(&control->uptime_ms,
            (uint32_t)(((uint64_t)invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0)
                - started) / 1000000u), __ATOMIC_RELEASE);
        for (unsigned i = 0; i < 32; i++) {
            uint8_t byte = 0;
            int aux = 0;
            int taken = ones_ps2_take(&controller, &byte, &aux);
            if (taken < 0)
                fail(0x220u + (uint64_t)(-taken), process);
            if (taken == 0)
                break;
            /* 鼠标字节（AUX）现在不消费：拖尾去掉之后没有指针画面要更新。 */
            if (aux)
                continue;
            ring_push(control, byte);
            forwarded++;
            taken_now++;
        }
        drain_log(control, &log);
        uint64_t now = (uint64_t)invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
        if (taken_now) {
            last_input = now;
            __atomic_store_n(&control->dirty, 1u, __ATOMIC_RELEASE);
        }
        if (__atomic_load_n(&control->dirty, __ATOMIC_ACQUIRE)) {
            /* 模块画完才贴：dirty 由模块清，root 只在它变化时搬像素。 */
            blit(canvas_pixels, screen, screen_width, screen_height, pitch);
            __atomic_store_n(&control->dirty, 0u, __ATOMIC_RELEASE);
        }
#ifdef ONES_PANEL_LIVE
        /* 手动演示：不自己退出，关窗口/QMP quit 由使用者决定。 */
        (void)last_input;
        (void)started;
#else
        if (last_input && now - last_input > IDLE_EXIT_NS)
            break;
        if (now - started > RUN_LIMIT_NS)
            break;
#endif
        while ((uint64_t)invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0) - now < POLL_NS)
            __asm__ volatile("pause");
    }

    /* 收尾：让模块退出、等它落干净，再贴最后一帧。 */
    __atomic_store_n(&control->stop, 1u, __ATOMIC_RELEASE);
    uint64_t now = (uint64_t)invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    zero_experimental_wait_process_wait_descriptor_t wait = {
        .size = sizeof(wait),
        .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
        .deadline_ns = now + WAIT_BUDGET_NS,
    };
    long waited = invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT,
                         (uint64_t)process, (uint64_t)&wait, 0, 0, 0, 0);
    if (waited)
        fail(0x120u + (uint64_t)(waited < 0 ? -waited : waited), process);
    if (wait.exit_record.reason == ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_USER_FAULT) {
        /* 有 COM2 之后就不再把三个数硬塞进退出码：原样打出来。 */
        ones_serial_write(&log, "panel: fault vec=", 17);
        ones_serial_write_dec(&log, wait.exit_record.fault_vector);
        ones_serial_write(&log, " ip=", 4);
        ones_serial_write_hex(&log, wait.exit_record.fault_instruction_pointer, 16);
        ones_serial_write(&log, " addr=", 6);
        ones_serial_write_hex(&log, wait.exit_record.fault_address, 16);
        ones_serial_write(&log, "\n", 1);
        fail(0x500u, process);
    }
    if (wait.exit_record.reason != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL)
        fail(0x180u + wait.exit_record.reason, process);
    if (wait.exit_record.status != MODULE_EXPECTED_STATUS)
        fail(0x200u + wait.exit_record.status, process);

    blit(canvas_pixels, screen, screen_width, screen_height, pitch);
    ones_serial_write(&log, "panel: module done, blitted\n", 28);
    (void)invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
