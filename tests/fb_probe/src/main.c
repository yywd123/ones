/*
 * ones 显存状态面板：MMIO resource grant 的第一个真实消费者。
 *
 * 链路：
 *   1. PCI：root 以固件窗口为 authority 打开 MCFG window，映射一段 ECAM，枚举 bus0 找到
 *      Bochs VGA（1234:1111/0x030000），从 BAR0 读出 linear framebuffer 的物理基址。
 *   2. 模式：DISPI 寄存器走 I/O 端口 0x1CE(index)/0x1CF(data)，由 PIO grant 读出
 *      xres/yres/bpp —— 不假设 1024x768。
 *   3. 显存：CREATE(MMIO, BAR0 base, 页对齐长度) → MMIO_MAP 到 root 自己的 VA，
 *      长度按 pitch*yres 精确申请（授权范围就是实际要写的那一段）。
 *   4. 输入：PS/2 AUX 口，PIO grant 0x60/0x64 + IRQ 12 grant；控制器按"只有指针
 *      消费者"初始化（AUX 打开、键盘中断位清掉、不碰扫描码）。
 *   5. 绘制：每个真实位移事件重画一帧 —— 面板三个计数（ISR 投递 / 指针事件 /
 *      已画帧数，用方块数量表示）、最近 N 个点的拖尾、光标十字。
 *
 * 判据（坐标可预测）：
 *   注入序列是 dx=8 重复 N 次，所以最终 cursor_x 必须等于 start_x + 8*moves，
 *   且 sum_dx == 8*moves。root 把最终坐标/帧数写进记分页，再从同一页的第二个
 *   映射读回比对；像素也从显存读回校验（不是"画过就算"）。
 *
 * 红证人：--expect-no-mouse 构建里不注入鼠标时必须一次都不画（moves==0、
 *   frames==0），并断言光标位置上的像素不是我们的颜色。画面因此不可能
 *   "总是同一个东西"。
 */
#include <stddef.h>
#include <stdint.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/wait.h>
#include <zero/runtime.h>

#include "child_image.h"
#include "controller.h"
#include "fb_probe_boot.h"
#include "pointer.h"
#include "ps2_capability.h"

/* VA 布局：ECAM / 记分页 / 显存 / child 各占一段，互不重叠也不碰 root 映像。 */
#define ECAM_VA UINT64_C(0x40000000)
#define ECAM_MAP_BYTES UINT64_C(0x200000)
#define STATS_VA UINT64_C(0x50000000)
#define FB_VA UINT64_C(0x60000000)
/* 共享页的第二个消费者：一个只读统计页的 guest 进程。 */
#define CHILD_CODE_VA UINT64_C(0x7000000)
#define CHILD_STACK_VA UINT64_C(0x7800000)
#define CHILD_BOOT_VA UINT64_C(0x7900000)
#define CHILD_STATS_VA UINT64_C(0x7a00000)
#define PARENT_CODE_VA UINT64_C(0x7b00000)
#define PARENT_BOOT_VA UINT64_C(0x7c00000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)
#define CHILD_AUDIT_COOKIE UINT64_C(0x4f4e455346424355) /* "ONESFBCU" */

/* Bochs VGA 的 VRAM 是 16 MiB；申请范围超过它就是模式事实读错了。 */
#define FB_BAR_BYTES UINT64_C(0x1000000)

#define DISPI_PORT UINT64_C(0x1ce)
/*
 * DISPI 是**字宽**寄存器：索引写 0x1CE、数据读写 0x1CF。PIO grant 按字节粒度
 * 记账，所以"offset 0 处 16 位写 + offset 1 处 16 位读"需要一个连续的 4 字节
 * 窗口（0x1CE..0x1D1）；两字节窗口表达不了跨端口的字访问（offset 1 + width 2
 * 会越界）。多出来的 0x1D0/0x1D1 是宽度对齐的填充，见 doc/progress.md。
 */
#define DISPI_GRANT_BYTES UINT64_C(4)
#define DISPI_INDEX 0
#define DISPI_DATA 1

#define PS2_DATA_PORT UINT64_C(0x60)
#define PS2_STATUS_PORT UINT64_C(0x64)
#define PS2_POINTER_IRQ UINT64_C(12)

/* 面板几何：读回坐标必须和这里一一对应。 */
#define PANEL_X 16
#define PANEL_Y 16
#define PANEL_PAD 6
#define BLOCK 10
#define PANEL_STRIDE 12
#define PANEL_ROW_STRIDE 24
#define PANEL_MAX_BLOCKS 40
#define PANEL_WIDTH (PANEL_PAD * 2 + PANEL_MAX_BLOCKS * PANEL_STRIDE)
#define PANEL_HEIGHT (PANEL_PAD * 2 + 3 * PANEL_ROW_STRIDE)

/* 颜色（0xRRGGBB）。 */
#define RGB_BLACK UINT32_C(0x000000)
#define RGB_CURSOR UINT32_C(0xffff00)
#define RGB_CURSOR_CORE UINT32_C(0xffffff)
#define RGB_ROWS { UINT32_C(0x3060ff), UINT32_C(0x30ff60), UINT32_C(0xff3060) }

#define TRAIL_POINTS 24u
/* 拖尾最旧的点：绿通道 0x20 起，最新到 0xE0。 */
#define TRAIL_MAX_GREEN 0xe0u

#define STATS_MAGIC FB_STATS_MAGIC

#define POINTER_DELIVERY_BUDGET_NS UINT64_C(25000000000)
#define POINTER_ABSENT_BUDGET_NS UINT64_C(8000000000)
/* 注入器每秒一次、最多 20 次；12 次留出启动抖动余量。 */
#define TARGET_MOVES 12u

#ifdef ONES_FB_EXPECT_NO_MOUSE
#define FB_EXPECT_MOUSE 0
#else
#define FB_EXPECT_MOUSE 1
#endif

typedef struct fb_surface {
    volatile unsigned char *base;
    uint32_t width;
    uint32_t height;
    uint64_t pitch;
    uint32_t bytes;
} fb_surface_t;

typedef struct fb_panel_state {
    fb_surface_t surface;
    int32_t cursor_x;
    int32_t cursor_y;
    int32_t start_x;
    int32_t start_y;
    int64_t sum_dx;
    int64_t sum_dy;
    int64_t last_dx;
    int64_t last_dy;
    uint64_t moves;
    uint64_t deliveries;
    uint64_t frames;
    uint32_t redraw;
    uint64_t dropped;
    int32_t trail_x[TRAIL_POINTS];
    int32_t trail_y[TRAIL_POINTS];
    uint32_t trail_head;
    uint32_t trail_count;
} fb_panel_state_t;

static const uint32_t row_rgb[3] = RGB_ROWS;

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f)
{
    return zero_syscall6(number, a, b, c, d, e, f);
}

static __attribute__((noreturn)) void fail(uint64_t status)
{
    process_exit(status);
    __builtin_trap();
}

/* 失败/成功都带一行可解码的事实：串口 ring 里能看到实际数字。 */
static void emit(const char *text, uint64_t bytes)
{
    (void)invoke(SYSCALL_DEBUG_WRITE, (uint64_t)text, bytes, 0, 0, 0, 0);
}

static char *append_text(char *out, const char *text)
{
    while (*text)
        *out++ = *text++;
    return out;
}

static char *append_hex(char *out, uint64_t value, unsigned digits)
{
    static const char table[] = "0123456789abcdef";
    for (unsigned i = 0; i < digits; i++)
        out[i] = table[(value >> (4 * (digits - 1 - i))) & 0xf];
    return out + digits;
}

/* ---------------- 像素与绘制 ---------------- */

static void put_pixel(const fb_surface_t *surface, int32_t x, int32_t y,
                      uint32_t rgb)
{
    if (x < 0 || y < 0 || (uint32_t)x >= surface->width
            || (uint32_t)y >= surface->height)
        return;
    volatile unsigned char *p = surface->base
        + (uint64_t)(uint32_t)y * surface->pitch
        + (uint64_t)(uint32_t)x * surface->bytes;
    if (surface->bytes == 4) {
        p[0] = (unsigned char)(rgb & 0xff);
        p[1] = (unsigned char)((rgb >> 8) & 0xff);
        p[2] = (unsigned char)((rgb >> 16) & 0xff);
        p[3] = 0xff;
    } else if (surface->bytes == 3) {
        p[0] = (unsigned char)(rgb & 0xff);
        p[1] = (unsigned char)((rgb >> 8) & 0xff);
        p[2] = (unsigned char)((rgb >> 16) & 0xff);
    } else {
        uint16_t packed = (uint16_t)(((rgb >> 8) & 0xf800)
            | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x001f));
        p[0] = (unsigned char)(packed & 0xff);
        p[1] = (unsigned char)(packed >> 8);
    }
}

static uint32_t read_pixel(const fb_surface_t *surface, int32_t x, int32_t y)
{
    if (x < 0 || y < 0 || (uint32_t)x >= surface->width
            || (uint32_t)y >= surface->height)
        return 0xffffffffu;
    const volatile unsigned char *p = surface->base
        + (uint64_t)(uint32_t)y * surface->pitch
        + (uint64_t)(uint32_t)x * surface->bytes;
    if (surface->bytes == 4 || surface->bytes == 3)
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static void fill_rect(const fb_surface_t *surface, int32_t x, int32_t y,
                      int32_t w, int32_t h, uint32_t rgb)
{
    for (int32_t row = 0; row < h; row++)
        for (int32_t column = 0; column < w; column++)
            put_pixel(surface, x + column, y + row, rgb);
}

static void draw_row_blocks(const fb_surface_t *surface, uint32_t row,
                            uint64_t count, uint32_t rgb)
{
    uint32_t blocks = count > PANEL_MAX_BLOCKS
        ? PANEL_MAX_BLOCKS : (uint32_t)count;
    for (uint32_t i = 0; i < blocks; i++)
        fill_rect(surface, PANEL_X + PANEL_PAD + (int32_t)(i * PANEL_STRIDE),
                  PANEL_Y + PANEL_PAD + (int32_t)(row * PANEL_ROW_STRIDE),
                  BLOCK, BLOCK, rgb);
}

/* 拖尾颜色只随年龄变化：最新最亮，第 TRAIL_POINTS 新的最暗。 */
static uint32_t trail_rgb(uint32_t age)
{
    uint32_t green = TRAIL_MAX_GREEN
        - (TRAIL_MAX_GREEN - 0x20u) * age / (TRAIL_POINTS - 1);
    return (green << 8) | (green >> 2);
}

static void render(fb_panel_state_t *panel)
{
    const fb_surface_t *surface = &panel->surface;
    panel->frames++;
    /* 面板先清黑：三个计数每帧重画，画面上没有上一帧的残影。 */
    fill_rect(surface, PANEL_X, PANEL_Y, PANEL_WIDTH, PANEL_HEIGHT, RGB_BLACK);
    draw_row_blocks(surface, 0, panel->deliveries, row_rgb[0]);
    draw_row_blocks(surface, 1, panel->moves, row_rgb[1]);
    draw_row_blocks(surface, 2, panel->frames, row_rgb[2]);

    for (uint32_t age = 0; age < panel->trail_count; age++) {
        uint32_t index = (panel->trail_head + TRAIL_POINTS - 1 - age)
            % TRAIL_POINTS;
        fill_rect(surface, panel->trail_x[index] - 1,
                  panel->trail_y[index] - 1, 3, 3, trail_rgb(age));
    }

    fill_rect(surface, panel->cursor_x - 7, panel->cursor_y - 1, 15, 3,
              RGB_CURSOR);
    fill_rect(surface, panel->cursor_x - 1, panel->cursor_y - 7, 3, 15,
              RGB_CURSOR);
    fill_rect(surface, panel->cursor_x - 2, panel->cursor_y - 2, 5, 5,
              RGB_CURSOR_CORE);
}

/* 指针事件 sink：只累加，不直接画（画在 IRQ 处理尾部统一发生）。 */
static int pointer_sink(void *context, const ones_ps2_event_t *event)
{
    fb_panel_state_t *panel = context;
    if (!panel || !event || event->kind != ONES_PS2_EVENT_KIND_POINTER)
        return -1;
    /* 拖尾压的是"这次位移之前"的位置。 */
    panel->trail_x[panel->trail_head] = panel->cursor_x;
    panel->trail_y[panel->trail_head] = panel->cursor_y;
    panel->trail_head = (panel->trail_head + 1) % TRAIL_POINTS;
    if (panel->trail_count < TRAIL_POINTS)
        panel->trail_count++;

    int32_t x = panel->cursor_x + event->dx;
    int32_t y = panel->cursor_y - event->dy; /* IMPS/2 的 Y 向上为正 */
    if (x < 8)
        x = 8;
    if (y < 8)
        y = 8;
    if ((uint32_t)x > panel->surface.width - 9)
        x = (int32_t)panel->surface.width - 9;
    if ((uint32_t)y > panel->surface.height - 9)
        y = (int32_t)panel->surface.height - 9;
    panel->cursor_x = x;
    panel->cursor_y = y;
    panel->sum_dx += event->dx;
    panel->sum_dy += event->dy;
    panel->last_dx = event->dx;
    panel->last_dy = event->dy;
    panel->moves++;
    panel->redraw = 1;
    return 0;
}

/* ---------------- grant 辅助 ---------------- */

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

static long describe_grant(long grant)
{
    zero_experimental_resource_grant_description_t description = {
        .size = sizeof(description),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
    };
    return invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_DESCRIBE,
                  (uint64_t)grant, (uint64_t)&description, 0, 0, 0, 0);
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

static long mmio_unmap(long grant, uint64_t target, uint64_t length)
{
    zero_experimental_resource_grant_mmio_unmap_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .target_virtual_address = target,
        .length = length,
    };
    return invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_MMIO_UNMAP,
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

/*
 * DISPI 读一个 16 位寄存器。先试字宽访问；QEMU 的 portio 区域若只接受某个
 * 宽度，字读会得到 0xffff（未分配端口）。调用者用 ID 寄存器判断哪种宽度
 * 真的工作，再固定下来——不猜。
 */
static long dispi_read_word(long grant, uint16_t index)
{
    if (pio_write(grant, DISPI_INDEX, 2, index) != 0)
        return -1;
    return pio_read(grant, DISPI_DATA, 2);
}

static long dispi_read_byte_pair(long grant, uint16_t index)
{
    /* 字节宽度：低字节在 0x1CF、高字节在 0x1D0（同一份 4 字节 grant 内）。 */
    if (pio_write(grant, DISPI_INDEX, 1, index) != 0)
        return -1;
    long low = pio_read(grant, DISPI_DATA, 1);
    if (low < 0)
        return -1;
    long high = pio_read(grant, DISPI_DATA + 1, 1);
    if (high < 0)
        return -1;
    return (low & 0xff) | ((high & 0xff) << 8);
}

/* ---------------- 引导 ---------------- */

/* ---------------- 共享页消费者：一个只读统计页的 guest 进程 ---------------- */

static long create_stats_reader(uint64_t quota_domain, uint64_t *out_identity)
{
    zero_experimental_construction_process_create_descriptor_t create = {
        .size = sizeof(create),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .quota_domain = quota_domain,
        .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
            | ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE
            | CAP_RIGHT_CLOSE,
        .abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
        .audit_cookie = CHILD_AUDIT_COOKIE,
    };
    long process = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_CREATE,
        (uint64_t)&create, 0, 0, 0, 0, 0);
    if (process < 0)
        return process;
    zero_experimental_construction_process_inspect_descriptor_t inspect = {
        .size = sizeof(inspect),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_PROCESS_INSPECT,
               (uint64_t)process, (uint64_t)&inspect, 0, 0, 0, 0)
        || inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
        || inspect.process_identity == 0)
        return -1;
    *out_identity = inspect.process_identity;
    return process;
}

static void launch_stats_reader(long process, long stats_page,
                                const fb_child_boot_t *boot)
{
    if (sizeof(child_image) > ZERO_PAGE_SIZE)
        fail(198);
    /* 代码页：本进程可写地拷进去，再收回写权并 seal，最后只读映射给 child。 */
    long code = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_PROTECT | CAP_RIGHT_MEMORY_SEAL
            | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (code < 0
        || invoke(SYSCALL_MEMORY_MAP, code, PARENT_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(198);
    for (unsigned i = 0; i < sizeof(child_image); i++)
        ((volatile unsigned char *)PARENT_CODE_VA)[i] = child_image[i];
    if (invoke(SYSCALL_MEMORY_PROTECT, code, MEMORY_PROT_READ, 0, 0, 0, 0)
        || invoke(SYSCALL_MEMORY_SEAL, code, 0, ZERO_PAGE_SIZE,
               MEMORY_SEAL_EXEC_FINAL | MEMORY_SEAL_NO_WRITE, 0, 0)
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               code, (uint64_t)process, CHILD_CODE_VA,
               MEMORY_PROT_READ | MEMORY_PROT_EXEC, 0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, code, 0, 0, 0, 0, 0))
        fail(199);

    long stack = invoke(SYSCALL_MEMORY_CREATE, CHILD_STACK_BYTES,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (stack < 0
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               stack, (uint64_t)process, CHILD_STACK_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0))
        fail(199);

    long boot_memory = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (boot_memory < 0
        || invoke(SYSCALL_MEMORY_MAP, boot_memory, PARENT_BOOT_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(199);
    for (unsigned i = 0; i < sizeof(*boot); i++)
        ((volatile unsigned char *)PARENT_BOOT_VA)[i] =
            ((const unsigned char *)boot)[i];
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
               boot_memory, (uint64_t)process, CHILD_BOOT_VA, MEMORY_PROT_READ,
               0, 0)
        || invoke(SYSCALL_MEMORY_UNMAP, boot_memory, 0, 0, 0, 0, 0))
        fail(199);

    /* 统计页就是那个同一份 memory object：只读装进 child，root 那侧仍是 RW。 */
    if (invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
            stats_page, (uint64_t)process, CHILD_STATS_VA, MEMORY_PROT_READ,
            0, 0))
        fail(199);

    zero_experimental_construction_thread_create_request_t thread = {
        .size = sizeof(thread),
        .version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
        .process = (uint64_t)process,
        .instruction_pointer = CHILD_CODE_VA,
        .stack_pointer = CHILD_STACK_VA + CHILD_STACK_BYTES - 16,
        .stack_base = CHILD_STACK_VA,
        .stack_size = CHILD_STACK_BYTES,
        .rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START
            | CAP_RIGHT_CLOSE,
        .initial_argument0 = CHILD_BOOT_VA,
        .initial_argument1 = 0,
    };
    long handle = invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_CREATE,
        (uint64_t)&thread, 0, 0, 0, 0, 0);
    if (handle < 0
        || invoke(ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_THREAD_START,
               (uint64_t)handle, 0, 0, 0, 0, 0))
        fail(199);
}

static uint64_t wait_stats_reader(long process, uint64_t identity)
{
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(200);
    zero_experimental_wait_process_wait_descriptor_t wait = {
        .size = sizeof(wait),
        .version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
        .deadline_ns = (uint64_t)now + UINT64_C(20000000000),
    };
    if (invoke(ZERO_EXPERIMENTAL_WAIT_SYSCALL_PROCESS_WAIT, (uint64_t)process,
            (uint64_t)&wait, 0, 0, 0, 0)
        || wait.exit_record.record_size != sizeof(wait.exit_record)
        || wait.exit_record.reason
            != ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
        || wait.exit_record.process_identity != identity
        || wait.exit_record.audit_cookie != CHILD_AUDIT_COOKIE)
        fail(201);
    return (uint64_t)wait.exit_record.status;
}

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_quota_domain || facts.page_size != ZERO_PAGE_SIZE)
        fail(101);

    /* ---- 1. PCI：ECAM 里找到 Bochs VGA，读 BAR0 基址 ---- */
    /* 配置空间窗口的 authority 是固件窗口（ECAM 由固件描述），不再经过设备目录。 */
    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find((const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle)
        fail(102);
    uint64_t window = 0;
    if (zero_experimental_pci_window_open(fw->handle, 0, &window) != 0
            || !window)
        fail(103);
    zero_experimental_pci_window_descriptor_t descriptor;
    if (zero_experimental_pci_window_describe(window, &descriptor)
            != (int64_t)sizeof(descriptor)
            || descriptor.size != sizeof(descriptor)
            || descriptor.length < ECAM_MAP_BYTES)
        fail(104);
    if (zero_experimental_pci_window_map(window, 0, ECAM_MAP_BYTES, ECAM_VA)
            != 0)
        fail(105);

    /* ECAM 里 bus0/dev/function0 的 4 KiB 页步进：2 MiB 覆盖 32 个 device。 */
    volatile uint32_t *ecam = (volatile uint32_t *)(uintptr_t)ECAM_VA;
    int32_t vga_device = -1;
    for (uint32_t device = 0; device < 32; device++) {
        uint32_t id = ecam[(uint64_t)device * 0x8000 / 4];
        uint16_t vendor = (uint16_t)(id & 0xffff);
        uint16_t product = (uint16_t)(id >> 16);
        if (vendor != 0x1234 || product != 0x1111)
            continue;
        uint32_t class_rev = ecam[(uint64_t)device * 0x8000 / 4 + 2];
        if ((class_rev >> 24) != 0x03)
            continue;
        vga_device = (int32_t)device;
        break;
    }
    if (vga_device < 0)
        fail(106);
    uint32_t bar0 = ecam[(uint64_t)vga_device * 0x8000 / 4 + 4];
    uint32_t bar1 = ecam[(uint64_t)vga_device * 0x8000 / 4 + 5];
    if (bar0 == 0 || bar0 == 0xffffffffu || (bar0 & 1))
        fail(107);
    uint64_t bar_base = bar0 & ~UINT64_C(0xf);
    if (((bar0 >> 1) & 3) == 2) {
        if (bar1 == 0 || bar1 == 0xffffffffu)
            fail(107);
        bar_base |= (uint64_t)bar1 << 32;
    }
    if (bar_base == 0 || (bar_base & (ZERO_PAGE_SIZE - 1)))
        fail(108);
    if (zero_experimental_pci_window_unmap(window, ECAM_VA, ECAM_MAP_BYTES)
            != 0)
        fail(109);
    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)window, 0, 0, 0, 0, 0))
        fail(109);

    /* ---- 2. DISPI：真实显示模式（xres/yres/bpp）---- */
    long pio_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, 0, 0, 0, 0, 0);
    if (pio_space < 0)
        fail(110);
    long dispi_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, DISPI_PORT,
        DISPI_GRANT_BYTES,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (dispi_grant < 0)
        fail(111);

    uint64_t dispi_width = 2;
    long id = dispi_read_word(dispi_grant, 0);
    if (id < 0)
        fail(112);
    if ((id & 0xfff0) != 0xb0c0) {
        /* 字访问没落到寄存器：退回字节宽度的索引/数据访问。 */
        dispi_width = 1;
        id = dispi_read_byte_pair(dispi_grant, 0);
        if (id < 0)
            fail(112);
        if ((id & 0xfff0) != 0xb0c0)
            fail(112);
    }
    long xres = dispi_width == 2 ? dispi_read_word(dispi_grant, 1)
        : dispi_read_byte_pair(dispi_grant, 1);
    long yres = dispi_width == 2 ? dispi_read_word(dispi_grant, 2)
        : dispi_read_byte_pair(dispi_grant, 2);
    long bpp = dispi_width == 2 ? dispi_read_word(dispi_grant, 3)
        : dispi_read_byte_pair(dispi_grant, 3);
    long enabled = dispi_width == 2 ? dispi_read_word(dispi_grant, 4)
        : dispi_read_byte_pair(dispi_grant, 4);
    if (xres <= 0 || yres <= 0 || bpp <= 0 || enabled < 0)
        fail(112);
    if (xres < 320 || xres > 4096 || yres < 200 || yres > 2304
            || (bpp != 32 && bpp != 24 && bpp != 16) || (enabled & 1) == 0)
        fail(113);

    fb_surface_t surface = {
        .base = (volatile unsigned char *)0,
        .width = (uint32_t)xres,
        .height = (uint32_t)yres,
        .bytes = (uint32_t)bpp / 8,
        .pitch = (uint64_t)xres * (uint64_t)(bpp / 8),
    };
    uint64_t fb_bytes = surface.pitch * surface.height;
    uint64_t fb_length = (fb_bytes + ZERO_PAGE_SIZE - 1)
        & ~(ZERO_PAGE_SIZE - 1);
    if (fb_length == 0 || fb_length > FB_BAR_BYTES)
        fail(114);

    /* ---- 3. MMIO grant：只申请真正要写的那一段显存 ---- */
    long mmio_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO, 0, 0, 0, 0, 0);
    if (mmio_space < 0)
        fail(120);
    long fb_grant = create_grant(mmio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO, bar_base, fb_length,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK);
    if (fb_grant < 0)
        fail(121);
    /* 读回形状：覆盖面必须就是 ECAM 报的那段 BAR，而且是 leaf（有父）。 */
    zero_experimental_resource_grant_description_t fb_description = {
        .size = sizeof(fb_description),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
    };
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_DESCRIBE,
            (uint64_t)fb_grant, (uint64_t)&fb_description, 0, 0, 0, 0) != 0)
        fail(126);
    if (fb_description.kind != ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO
        || fb_description.base != bar_base
        || fb_description.length != fb_length
        || fb_description.rights
            != ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK
        || fb_description.parent_slot == 0)
        fail(126);
    /* 负例：未页对齐的基址必须被拒（授权是范围，不是"这段 MMIO 都能用"）。 */
    if (create_grant(mmio_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO,
            bar_base + 1, ZERO_PAGE_SIZE,
            ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK)
        != -SYSCALL_EINVAL)
        fail(122);
    /* 负例：同一范围重复申请必须 -EBUSY。 */
    if (create_grant(mmio_space, ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO,
            bar_base, fb_length,
            ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK)
        != -SYSCALL_EBUSY)
        fail(123);
    if (mmio_map(fb_grant, 0, fb_length, FB_VA,
            ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ
                | ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_WRITE) != 0)
        fail(124);
    /* 负例：超出 grant 的映射长度必须 -ERANGE。 */
    if (mmio_map(fb_grant, 0, fb_length + ZERO_PAGE_SIZE, FB_VA,
            ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ) != -SYSCALL_ERANGE)
        fail(125);
    surface.base = (volatile unsigned char *)(uintptr_t)FB_VA;

    /* ---- 4. 记分页：root 写，另一个进程读（同一 address space 只能映射一次）---- */
    long stats_page = invoke(SYSCALL_MEMORY_CREATE, ZERO_PAGE_SIZE,
        CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
    if (stats_page < 0
        || invoke(SYSCALL_MEMORY_MAP, stats_page, STATS_VA,
               MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0))
        fail(130);

    /* ---- 5. PS/2 指针：PIO 两段 + IRQ 12 ---- */
    long data_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, PS2_DATA_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (data_grant < 0)
        fail(140);
    long status_grant = create_grant(pio_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, PS2_STATUS_PORT, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK);
    if (status_grant < 0)
        fail(141);
    long irq_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, 0, 0, 0, 0, 0);
    if (irq_space < 0)
        fail(142);
    long irq_grant = create_grant(irq_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, PS2_POINTER_IRQ, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK);
    if (irq_grant < 0)
        fail(143);

    ones_ps2_capability_io_t io_context = {
        .data_handle = (uint64_t)data_grant,
        .status_handle = (uint64_t)status_grant,
        .data_port = (uint16_t)PS2_DATA_PORT,
        .status_port = (uint16_t)PS2_STATUS_PORT,
    };
    ones_ps2_io_ops_t io;
    ones_ps2_capability_ops(&io_context, &io);
    ones_ps2_controller_t controller;
    ones_ps2_pointer_t pointer;
    __builtin_memset(&pointer, 0, sizeof(pointer));
    /* 只有指针消费者：AUX 打开、键盘中断位清掉、不碰扫描码。 */
    int init = ones_ps2_controller_init(&controller, &io,
        ONES_PS2_TARGET_POINTER);
    if (init != 0)
        fail(144 + (uint64_t)(-init));
    if (ones_ps2_flush(&controller) != 0)
        fail(150);
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM, (uint64_t)irq_grant,
            0, 0, 0, 0, 0) != 0)
        fail(151);

    fb_panel_state_t panel;
    __builtin_memset(&panel, 0, sizeof(panel));
    panel.surface = surface;
    panel.start_x = (int32_t)(surface.width / 2);
    /* 纵向起点放在下方四分点：拖尾落在黑底上，不会压在固件的启动 logo 上。 */
    panel.start_y = (int32_t)(surface.height * 3 / 4);
    panel.cursor_x = panel.start_x;
    panel.cursor_y = panel.start_y;

    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(152);
#if FB_EXPECT_MOUSE
    uint64_t deadline = (uint64_t)now + POINTER_DELIVERY_BUDGET_NS;
#else
    uint64_t deadline = (uint64_t)now + POINTER_ABSENT_BUDGET_NS;
#endif

    /* ---- 6. 中断循环：一次投递读干缓冲，有位移就重画一帧 ---- */
    for (;;) {
#if FB_EXPECT_MOUSE
        if (panel.moves >= TARGET_MOVES)
            break;
#endif
        zero_experimental_resource_grant_irq_wait_request_t wait = {
            .size = sizeof(wait),
            .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
            .deadline_ns = deadline,
        };
        long waited = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT,
            (uint64_t)irq_grant, (uint64_t)&wait, 0, 0, 0, 0);
        if (waited == -SYSCALL_ETIMEDOUT)
            break;
        if (waited != 0)
            fail(160 + (uint64_t)(-waited));

        zero_experimental_resource_grant_irq_delivery_t delivery;
        __builtin_memset(&delivery, 0, sizeof(delivery));
        if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_DELIVERY_READ,
                (uint64_t)irq_grant, (uint64_t)&delivery, sizeof(delivery),
                0, 0, 0) != 0)
            fail(153);
        if (delivery.size != sizeof(delivery) || delivery.sequence == 0
                || delivery.flags != 0)
            fail(154);
        panel.deliveries++;

        for (unsigned i = 0; i < 8; i++) {
            uint8_t byte = 0;
            int aux = 0;
            int taken = ones_ps2_take(&controller, &byte, &aux);
            if (taken < 0)
                fail(155);
            if (taken == 0)
                break;
            if (aux)
                (void)ones_ps2_pointer_byte(&pointer, byte, pointer_sink,
                    &panel);
            else
                panel.dropped++; /* 我们没认领键盘：读到就丢，不留在缓冲里 */
        }

        if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK,
                (uint64_t)irq_grant, delivery.sequence, 0,
                ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM, 0, 0) != 0)
            fail(156);

        if (panel.redraw) {
            panel.redraw = 0;
            render(&panel);
        }
    }

    /* ---- 7. 判据 ---- */
#if FB_EXPECT_MOUSE
    if (panel.moves == 0)
        fail(170);
    if (panel.moves < TARGET_MOVES)
        fail(171);
    if (panel.last_dx != 8)
        fail(172);
    if (panel.sum_dx != (int64_t)(8 * panel.moves))
        fail(173);
    if (panel.cursor_x != panel.start_x + panel.sum_dx)
        fail(174);
    if (panel.cursor_y != panel.start_y - panel.sum_dy)
        fail(175);
    if (panel.frames != panel.moves)
        fail(176);
    if (panel.deliveries == 0)
        fail(177);
#else
    /* 红证人：没有鼠标时一次都没画。 */
    if (panel.moves != 0 || panel.frames != 0)
        fail(178);
#endif

    /* 记分页：写一份、从同一页的第二个映射读回来。 */
    fb_stats_t stats;
    __builtin_memset(&stats, 0, sizeof(stats));
    stats.magic = STATS_MAGIC;
    stats.moves = panel.moves;
    stats.deliveries = panel.deliveries;
    stats.frames = panel.frames;
    stats.cursor_x = panel.cursor_x;
    stats.cursor_y = panel.cursor_y;
    stats.start_x = panel.start_x;
    stats.start_y = panel.start_y;
    stats.sum_dx = panel.sum_dx;
    stats.sum_dy = panel.sum_dy;
    stats.last_dx = panel.last_dx;
    stats.last_dy = panel.last_dy;
    stats.width = surface.width;
    stats.height = surface.height;
    stats.bpp = (uint64_t)surface.bytes * 8;
    stats.pitch = surface.pitch;
    stats.bar_base = bar_base;
    stats.bar_length = fb_length;
    stats.dispi_width = dispi_width;
    stats.expect_mouse = FB_EXPECT_MOUSE;
    stats.result = 1;
    *(volatile fb_stats_t *)(uintptr_t)STATS_VA = stats;

    /*
     * 共享页的证人必须是另一个 address space：Kernel 拒绝同一对象在同一进程里
     * 映射两次（-EBUSY），所以"再看一遍"只能由 guest 进程来做。它只读这一页，
     * 核对完才返回 0；非 0 就是第一个不符的字段（见 child.c 的码表）。
     */
    fb_child_boot_t child_boot = {
        .magic = FB_CHILD_BOOT_MAGIC,
        .stats_va = CHILD_STATS_VA,
        .expect_moves = panel.moves,
        .expect_frames = panel.frames,
        .expect_cursor_x = panel.cursor_x,
        .expect_cursor_y = panel.cursor_y,
        .expect_start_x = panel.start_x,
        .expect_sum_dx = panel.sum_dx,
        .expect_sum_dy = panel.sum_dy,
        .expect_width = surface.width,
        .expect_height = surface.height,
    };
    uint64_t reader_identity = 0;
    long reader = create_stats_reader(facts.root_quota_domain, &reader_identity);
    if (reader < 0)
        fail(180);
    launch_stats_reader(reader, stats_page, &child_boot);
    uint64_t reader_status = wait_stats_reader(reader, reader_identity);
    if (reader_status != 0)
        fail(0x200 + reader_status);

    /* ---- 8. 像素判据：从显存读回来 ---- */
#if FB_EXPECT_MOUSE
    if (read_pixel(&surface, panel.cursor_x, panel.cursor_y)
        != RGB_CURSOR_CORE)
        fail(181);
    if (read_pixel(&surface, panel.cursor_x + 5, panel.cursor_y)
        != RGB_CURSOR)
        fail(182);
    /* 最新一段拖尾落在"这次位移之前"的位置上。 */
    if (read_pixel(&surface, panel.cursor_x - 8, panel.cursor_y)
        != trail_rgb(0))
        fail(183);
    for (uint32_t row = 0; row < 3; row++) {
        int32_t x = PANEL_X + PANEL_PAD + BLOCK / 2;
        int32_t y = PANEL_Y + PANEL_PAD + (int32_t)(row * PANEL_ROW_STRIDE)
            + BLOCK / 2;
        if (read_pixel(&surface, x, y) != row_rgb[row])
            fail(184 + row);
    }
#else
    /* 什么都没画：光标位置和面板第一格都不该是我们的颜色。 */
    if (read_pixel(&surface, panel.start_x, panel.start_y) == RGB_CURSOR_CORE
        || read_pixel(&surface, panel.start_x + 5, panel.start_y)
            == RGB_CURSOR
        || read_pixel(&surface, PANEL_X + PANEL_PAD + BLOCK / 2,
               PANEL_Y + PANEL_PAD + BLOCK / 2) == row_rgb[0])
        fail(190);
#endif

    /* ---- 9. 撤销后置条件：有活映射时撤根 -EBUSY，UNMAP 之后才可撤 ---- */
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE,
            (uint64_t)mmio_space, 0, 0, 0, 0, 0) != -SYSCALL_EBUSY)
        fail(191);
    if (mmio_unmap(fb_grant, FB_VA, fb_length) != 0)
        fail(192);
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE,
            (uint64_t)mmio_space, 0, 0, 0, 0, 0) != 0)
        fail(193);
    if (describe_grant(fb_grant) != -SYSCALL_EKEYREVOKED)
        fail(194);

    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE,
            (uint64_t)pio_space, 0, 0, 0, 0, 0) != 0)
        fail(195);
    if (invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_RELEASE,
            (uint64_t)irq_space, 0, 0, 0, 0, 0) != 0)
        fail(196);

    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)fb_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)data_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)status_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)dispi_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)irq_grant, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)mmio_space, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)pio_space, 0, 0, 0, 0, 0)
        || invoke(SYSCALL_CAP_CLOSE, (uint64_t)irq_space, 0, 0, 0, 0, 0))
        fail(197);

    /* 一行事实：mode / bar / 坐标 / 帧数，串口 ring 解码后可核对。 */
    char line[192];
    char *cursor = append_text(line, "ones fb-panel: mode=");
    cursor = append_hex(cursor, (uint64_t)surface.width, 4);
    cursor = append_text(cursor, "x");
    cursor = append_hex(cursor, (uint64_t)surface.height, 4);
    cursor = append_text(cursor, "x");
    cursor = append_hex(cursor, (uint64_t)surface.bytes * 8, 2);
    cursor = append_text(cursor, " bar=");
    cursor = append_hex(cursor, bar_base, 8);
    cursor = append_text(cursor, " len=");
    cursor = append_hex(cursor, fb_length, 6);
    cursor = append_text(cursor, " dispi=");
    cursor = append_hex(cursor, dispi_width, 1);
    cursor = append_text(cursor, " start=");
    cursor = append_hex(cursor, (uint64_t)panel.start_x, 4);
    cursor = append_text(cursor, ",");
    cursor = append_hex(cursor, (uint64_t)panel.start_y, 4);
    cursor = append_text(cursor, " final=");
    cursor = append_hex(cursor, (uint64_t)panel.cursor_x, 4);
    cursor = append_text(cursor, ",");
    cursor = append_hex(cursor, (uint64_t)panel.cursor_y, 4);
    cursor = append_text(cursor, " moves=");
    cursor = append_hex(cursor, panel.moves, 2);
    cursor = append_text(cursor, " irq=");
    cursor = append_hex(cursor, panel.deliveries, 2);
    cursor = append_text(cursor, " frames=");
    cursor = append_hex(cursor, panel.frames, 2);
    cursor = append_text(cursor, " dropped=");
    cursor = append_hex(cursor, panel.dropped, 2);
    cursor = append_text(cursor, "\n");
    emit(line, (uint64_t)(cursor - line));

    (void)invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
