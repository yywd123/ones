/*
 * ones 交互式显存面板（fb-panel）。
 *
 * 与 fb-probe 的关系：链路相同、判定相反。fb-probe 是一次性探针 —— 断言跑完就
 * 退出，窗口停在最后一帧；fb-panel 不退出，约 10Hz 重画一帧，把实时状态用
 * 8x16 点阵打到屏幕上，鼠标十字与拖尾继续跟着真实指针事件走。
 *
 * 链路（全部在 root 内，没有 guest 子进程、没有断言要把结果写进共享页）：
 *   1. PCI：catalog 打开 MCFG window → 映射 ECAM → 枚举 bus0 找 Bochs VGA
 *      （1234:1111/0x030000）→ 从 BAR0 读 linear framebuffer 物理基址。
 *   2. 模式：DISPI 端口 0x1CE/0x1CF 读 xres/yres/bpp（不假设 1024x768）。
 *   3. 显存：ROOT_OPEN(MMIO) → CREATE(BAR0, pitch*yres 页对齐) → MMIO_MAP。
 *   4. 输入：PIO 0x60/0x64 + IRQ 1(键盘)/IRQ 12(指针) 两条 leaf。控制器按
 *      KEYBOARD|POINTER 初始化；一次投递读干缓冲，按 AUX 位路由。
 *   5. 显示：文字面板（启动耗时/运行时长/键鼠/IRQ/帧数）、拖尾、光标十字。
 *
 * 时间口径（CLOCK_MONOTONIC 是 HPET）：
 *   boot = 进入 ones_init 那一刻的时钟读数。QEMU 的 HPET 主计数器在启用前不计数，
 *          所以这个数不等于固件墙钟时间（实测 ~0.2s，而 qemu 起来到画面约 4~5s）；
 *          它衡量的是"内核时钟源起点 → 本程序入口"。
 *   init = ones_init 入口 → 首帧可显示（本程序自己的启动耗时，含全屏清黑）
 *   up   = 首帧 → 当前帧（本程序的运行时长）
 *
 * 失败仍然用不同 PROCESS_EXIT 码区分阶段（交互模式没有 exit code 判定，
 * 但失败要能在串口 ring 里被认出来）。正常路径永远不退出。
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/x86_64.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/wait.h>
#include <zero/runtime.h>

#include "controller.h"
#include "font8x16.h"
#include "keyboard.h"
#include "keymap.h"
#include "pointer.h"
#include "ps2_capability.h"

/* VA 布局：ECAM / 显存两段，互不重叠也不碰 root 映像。 */
#define ECAM_VA UINT64_C(0x40000000)
#define ECAM_MAP_BYTES UINT64_C(0x200000)
#define FB_VA UINT64_C(0x60000000)

/* Bochs VGA 的 VRAM 是 16 MiB；申请范围超过它就是模式事实读错了。 */
#define FB_BAR_BYTES UINT64_C(0x1000000)

#define DISPI_PORT UINT64_C(0x1ce)
/* DISPI 是字宽寄存器：4 字节窗口（0x1CE..0x1D1）才能表达 offset 1 的 16 位读。 */
#define DISPI_GRANT_BYTES UINT64_C(4)
#define DISPI_INDEX 0
#define DISPI_DATA 1

#define PS2_DATA_PORT UINT64_C(0x60)
#define PS2_STATUS_PORT UINT64_C(0x64)
#define PS2_KEYBOARD_IRQ UINT64_C(1)
#define PS2_POINTER_IRQ UINT64_C(12)

/* ---------------- 颜色与几何 ---------------- */

#define RGB_BLACK UINT32_C(0x000000)
#define RGB_CURSOR UINT32_C(0xffff00)
#define RGB_CURSOR_CORE UINT32_C(0xffffff)
#define RGB_TITLE UINT32_C(0x40c0ff)
#define RGB_TEXT UINT32_C(0xc8d8e8)
#define RGB_TEXT_DIM UINT32_C(0x8090a0)
#define RGB_GRAPH_OK UINT32_C(0x30d060)
#define RGB_GRAPH_WARN UINT32_C(0xe0c020)
#define RGB_GRAPH_BAD UINT32_C(0xe04040)
#define RGB_GRAPH_AXIS UINT32_C(0x304050)

/* 文字面板：固定位置 + 固定行数，每帧整块清黑再画。 */
#define TEXT_X 16
#define TEXT_Y 16
#define TEXT_PAD 8
#define TEXT_COLUMNS 42
#define TEXT_LINES 8
#define TEXT_LINE_HEIGHT 18
#define TEXT_WIDTH (ONES_FONT_WIDTH * TEXT_COLUMNS + TEXT_PAD * 2)
#define TEXT_HEIGHT (TEXT_LINE_HEIGHT * TEXT_LINES + TEXT_PAD * 2)

/*
 * 渲染耗时 sparkline：每帧新增一列，滚动更新，所以只重画一列。
 *
 * 画的是"这一帧花在绘制上的时间"，不是"两次渲染的间隔"——后者在 idle 时反而是
 * 最大值（只有 100ms tick 在触发），看起来像"闲着更慢"。纵轴 0..3ms。
 */
#define GRAPH_X TEXT_X
#define GRAPH_Y (TEXT_Y + TEXT_HEIGHT + 10)
#define GRAPH_WIDTH 240
#define GRAPH_HEIGHT 40
#define GRAPH_SPAN_US 3000u   /* 纵轴 0..3ms */
#define GRAPH_TARGET_US 1000u /* 1ms：超过就值得看一眼 */

#define TRAIL_POINTS 24u
/* 拖尾最旧的点：绿通道 0x38 起（fb-probe 用 0x20，面板背景大、太暗看不清），
 * 最新到 0xE0。 */
#define TRAIL_MIN_GREEN 0x38u
#define TRAIL_MAX_GREEN 0xe0u

/* 每帧重画文字区 + 拖尾 + 光标，10Hz 足够看清计数在动。 */
#define TICK_NS UINT64_C(100000000)
/* 有输入时最多 40Hz 重画：鼠标拖动要跟手，但不能每个包都重画整块文字。 */
#define MIN_FRAME_NS UINT64_C(25000000)

/* 一次投递里最多读这么多字节：i8042 缓冲有限，够读干一次突发即可。 */
/*
 * 一次投递要读干缓冲。16 太小：连续移动会一次排进几十字节，剩下的留在
 * i8042 里而边沿已经用掉，之后就再没有中断来取——鼠标表现为"永久停住"。
 */
#define DRAIN_LIMIT 256u

typedef struct fb_surface {
    volatile unsigned char *base;
    uint32_t width;
    uint32_t height;
    uint64_t pitch;
    uint32_t bytes;
} fb_surface_t;

typedef struct text_line {
    char text[TEXT_COLUMNS + 2];
    uint32_t length;
} text_line_t;

typedef struct fb_panel {
    fb_surface_t surface;
    int32_t cursor_x;
    int32_t cursor_y;
    int32_t trail_x[TRAIL_POINTS];
    int32_t trail_y[TRAIL_POINTS];
    uint32_t trail_head;
    uint32_t trail_count;

    /* 上一帧画下去的位置：擦除它们，而不是整屏重画。 */
    int32_t drawn_x[TRAIL_POINTS];
    int32_t drawn_y[TRAIL_POINTS];
    uint32_t drawn_count;
    int32_t drawn_cursor_x;
    int32_t drawn_cursor_y;
    int cursor_drawn;

    uint8_t buttons;
    /* 夹到屏幕边时置位：光标会闪烁，按 Esc 回中间。 */
    int at_edge;
    uint64_t moves;
    uint64_t button_edges;
    uint64_t key_bytes;
    uint64_t key_events;
    uint64_t key_down;
    uint64_t key_up;
    uint64_t key_noev;
    uint8_t last_scan;
    int have_scan;
    /* 最近按下的 4 个键码（Set 2），让"输入到底有没有到"一眼可见。 */
    uint8_t hist[4];
    uint32_t hist_count;

    /* 键义 → 文本：解码器只给 Set 2 码，字符映射与编辑语义在这一层。 */
    char typed[64];
    uint32_t typed_len;
    int shift;

    /* 不在中断路径上读到的字节数：用来观察"缓冲里攒着没人取"的情况。 */
    uint64_t polled_bytes;

    uint64_t deliveries_key;
    uint64_t deliveries_mouse;
    uint64_t acks;
    uint64_t missed;
    uint64_t slot_busy;

    /*
     * 上一帧真正画上去的每行文本：内容没变的行不擦不画。
     * 整块清屏再整块重画会在扫出时闪（10Hz 肉眼可见）。
     */
    char shown[TEXT_LINES][TEXT_COLUMNS + 2];
    int shown_valid;

    uint64_t frames;
    uint64_t last_frame_ns;
    /* sparkline：最近一帧的绘制耗时（微秒），不是渲染间隔。 */
    uint32_t graph_index;
    uint32_t graph_last_us;
    int graph_cleared;

    uint64_t boot_ns;
    uint64_t init_ns;
    uint64_t ready_ns;
} fb_panel_t;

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

static int64_t clock_ns(void)
{
    long now = invoke(SYSCALL_CLOCK_MONOTONIC, 0, 0, 0, 0, 0, 0);
    if (now < 0)
        fail(100);
    return (int64_t)now;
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

static void fill_rect(const fb_surface_t *surface, int32_t x, int32_t y,
                      int32_t w, int32_t h, uint32_t rgb)
{
    for (int32_t row = 0; row < h; row++)
        for (int32_t column = 0; column < w; column++)
            put_pixel(surface, x + column, y + row, rgb);
}

/* 拖尾颜色只随年龄变化：最新最亮，第 TRAIL_POINTS 新的最暗。 */
static uint32_t trail_rgb(uint32_t age)
{
    uint32_t green = TRAIL_MAX_GREEN
        - (TRAIL_MAX_GREEN - TRAIL_MIN_GREEN) * age / (TRAIL_POINTS - 1);
    return (green << 8) | (green >> 2);
}

/* ---------------- 文本行 ---------------- */

static void line_reset(text_line_t *line)
{
    line->length = 0;
    line->text[0] = 0;
}

static void line_char(text_line_t *line, char c)
{
    if (line->length + 1 >= sizeof(line->text))
        return;
    line->text[line->length++] = c;
    line->text[line->length] = 0;
}

static void line_text(text_line_t *line, const char *text)
{
    while (*text)
        line_char(line, *text++);
}

static void line_dec(text_line_t *line, uint64_t value)
{
    char digits[24];
    unsigned count = 0;
    if (value == 0) {
        line_char(line, '0');
        return;
    }
    while (value && count < sizeof(digits)) {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    }
    while (count)
        line_char(line, digits[--count]);
}

static void line_dec_width(text_line_t *line, uint64_t value, unsigned width)
{
    char digits[24];
    unsigned count = 0;
    while (value && count < sizeof(digits)) {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    }
    while (count < width && count < sizeof(digits))
        digits[count++] = '0';
    while (count)
        line_char(line, digits[--count]);
}

static void line_hex(text_line_t *line, uint64_t value, unsigned digits)
{
    static const char table[] = "0123456789ABCDEF";
    for (unsigned i = 0; i < digits; i++)
        line_char(line, table[(value >> (4 * (digits - 1 - i))) & 0xf]);
}

/* ns → "12.3" / "3.214"（秒 + 小数位，整数部分不补零）。 */
static void line_seconds(text_line_t *line, uint64_t ns, unsigned decimals)
{
    uint64_t scale = 1;
    for (unsigned i = 0; i < decimals; i++)
        scale *= 10;
    uint64_t units = ns / (UINT64_C(1000000000) / scale);
    line_dec(line, units / scale);
    line_char(line, '.');
    line_dec_width(line, units % scale, decimals);
    line_char(line, 's');
}

static void draw_glyph(const fb_surface_t *surface, int32_t x, int32_t y,
                       char c, uint32_t rgb)
{
    uint8_t code = (uint8_t)c;
    if (code < ONES_FONT_FIRST || code > ONES_FONT_LAST)
        code = '?';
    const uint8_t *glyph = ones_font8x16
        + (unsigned)(code - ONES_FONT_FIRST) * ONES_FONT_HEIGHT;
    for (unsigned row = 0; row < ONES_FONT_HEIGHT; row++) {
        uint8_t bits = glyph[row];
        if (!bits)
            continue;
        for (unsigned column = 0; column < ONES_FONT_WIDTH; column++)
            if (bits & (uint8_t)(0x80u >> column))
                put_pixel(surface, x + (int32_t)column, y + (int32_t)row,
                          rgb);
    }
}

static void draw_line(const fb_surface_t *surface, int32_t x, int32_t y,
                      const text_line_t *line, uint32_t rgb)
{
    for (uint32_t i = 0; i < line->length; i++)
        draw_glyph(surface, x + (int32_t)(i * ONES_FONT_WIDTH), y,
                   line->text[i], rgb);
}

/* ---------------- 状态行 ---------------- */

static void build_lines(const fb_panel_t *panel, uint64_t now,
                        text_line_t *lines)
{
    uint64_t up_ns = now > panel->ready_ns ? now - panel->ready_ns : 0;
    uint64_t fps = up_ns ? panel->frames * UINT64_C(1000000000) / up_ns : 0;

    line_reset(&lines[0]);
    line_text(&lines[0], "ones fb-panel ");
    line_dec(&lines[0], panel->surface.width);
    line_char(&lines[0], 'x');
    line_dec(&lines[0], panel->surface.height);
    line_char(&lines[0], 'x');
    line_dec(&lines[0], (uint64_t)panel->surface.bytes * 8);
    line_text(&lines[0], "  keys ");
    if (panel->hist_count == 0) {
        line_text(&lines[0], "--");
    } else {
        uint32_t shown = panel->hist_count < 4 ? panel->hist_count : 4;
        for (uint32_t i = 0; i < shown; i++) {
            uint32_t index = (panel->hist_count - shown + i) % 4;
            if (i)
                line_text(&lines[0], ".");
            line_hex(&lines[0], panel->hist[index], 2);
        }
    }

    line_reset(&lines[1]);
    line_text(&lines[1], "boot ");
    line_seconds(&lines[1], panel->boot_ns, 3);
    line_text(&lines[1], "  init ");
    line_seconds(&lines[1], panel->init_ns, 3);
    line_text(&lines[1], "  up ");
    line_seconds(&lines[1], up_ns, 1);

    line_reset(&lines[2]);
    line_text(&lines[2], "frames ");
    line_dec(&lines[2], panel->frames);
    line_text(&lines[2], "  fps ");
    line_dec(&lines[2], fps);
    line_text(&lines[2], "  miss ");
    line_dec(&lines[2], panel->missed);

    line_reset(&lines[3]);
    line_text(&lines[3], "kbd scan=");
    if (panel->have_scan)
        line_hex(&lines[3], panel->last_scan, 2);
    else
        line_text(&lines[3], "--");
    line_text(&lines[3], "  ev=");
    line_dec(&lines[3], panel->key_events);
    line_text(&lines[3], "  dn=");
    line_dec(&lines[3], panel->key_down);
    line_text(&lines[3], "  up=");
    line_dec(&lines[3], panel->key_up);

line_reset(&lines[4]);
    line_text(&lines[4], "mse x=");
    line_dec_width(&lines[4], (uint64_t)panel->cursor_x, 4);
    line_text(&lines[4], " y=");
    line_dec_width(&lines[4], (uint64_t)panel->cursor_y, 4);
    line_text(&lines[4], "  b=");
    line_dec(&lines[4], panel->buttons);
    line_text(&lines[4], "  be=");
    line_dec(&lines[4], panel->button_edges);
    line_text(&lines[4], "  mv=");
    line_dec(&lines[4], panel->moves);

    line_reset(&lines[5]);
    line_text(&lines[5], "irq kbd=");
    line_dec(&lines[5], panel->deliveries_key);
    line_text(&lines[5], "  mse=");
    line_dec(&lines[5], panel->deliveries_mouse);
    line_text(&lines[5], "  ack=");
    line_dec(&lines[5], panel->acks);

    line_reset(&lines[6]);
    line_text(&lines[6], "trail ");
    line_dec(&lines[6], panel->trail_count);
    line_text(&lines[6], " pts  noev ");
    line_dec(&lines[6], panel->key_noev);
    line_text(&lines[6], "  busy ");
    line_dec(&lines[6], panel->slot_busy);

    /* 提示行兼作打字回显：只留最右 room 个字符，尾部可见。 */
    line_reset(&lines[7]);
    line_text(&lines[7], "type ");
    {
        uint32_t room = TEXT_COLUMNS - 6;
        uint32_t start = panel->typed_len > room ? panel->typed_len - room : 0;
        for (uint32_t i = start; i < panel->typed_len; i++)
            line_char(&lines[7], panel->typed[i]);
    }
}

/* ---------------- 一帧 ---------------- */

static int same_text(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void copy_text(char *dst, const char *src)
{
    while (*src)
        *dst++ = *src++;
    *dst = 0;
}

/* 一列柱：先清掉这一列，再按高度画；越界一律夹在框内。 */
static void draw_graph_column(fb_panel_t *panel, uint32_t us)
{
    const fb_surface_t *surface = &panel->surface;
    int32_t x = GRAPH_X + (int32_t)(panel->graph_index % GRAPH_WIDTH);
    fill_rect(surface, x, GRAPH_Y, 1, GRAPH_HEIGHT, RGB_BLACK);

    uint32_t height = us * GRAPH_HEIGHT / GRAPH_SPAN_US;
    if (height == 0)
        height = 1;
    if (height > GRAPH_HEIGHT)
        height = GRAPH_HEIGHT;
    uint32_t rgb = us <= GRAPH_TARGET_US ? RGB_GRAPH_OK
                 : (us <= GRAPH_TARGET_US * 3 ? RGB_GRAPH_WARN : RGB_GRAPH_BAD);
    fill_rect(surface, x, GRAPH_Y + GRAPH_HEIGHT - (int32_t)height, 1,
              (int32_t)height, rgb);
    /* 目标线：被柱子盖掉时让柱子赢，所以不重画在上面。 */
    if ((int32_t)height < GRAPH_HEIGHT - (int32_t)(GRAPH_HEIGHT * GRAPH_TARGET_US
                / GRAPH_SPAN_US))
        fill_rect(surface, x, GRAPH_Y + GRAPH_HEIGHT
                  - (int32_t)(GRAPH_HEIGHT * GRAPH_TARGET_US / GRAPH_SPAN_US),
                  1, 1, RGB_GRAPH_AXIS);
}

static void render(fb_panel_t *panel, uint64_t now)
{
    uint64_t render_start = (uint64_t)clock_ns();
    const fb_surface_t *surface = &panel->surface;

    /* 1. 擦掉上一帧画下去的东西：整屏只有这几小块是脏的。 */
    for (uint32_t i = 0; i < panel->drawn_count; i++)
        fill_rect(surface, panel->drawn_x[i] - 1, panel->drawn_y[i] - 1,
                  3, 3, RGB_BLACK);
    if (panel->cursor_drawn)
        fill_rect(surface, panel->drawn_cursor_x - 8,
                  panel->drawn_cursor_y - 8, 17, 17, RGB_BLACK);

    /* 2. 文字面板：只擦/重画内容变了的行，避免整块清屏造成的闪烁。 */
    text_line_t lines[TEXT_LINES];
    build_lines(panel, now, lines);
    for (uint32_t i = 0; i < TEXT_LINES; i++) {
        if (panel->shown_valid && same_text(panel->shown[i], lines[i].text))
            continue;
        fill_rect(surface, TEXT_X + TEXT_PAD,
                  TEXT_Y + TEXT_PAD + (int32_t)(i * TEXT_LINE_HEIGHT),
                  TEXT_WIDTH - TEXT_PAD * 2, TEXT_LINE_HEIGHT, RGB_BLACK);
        draw_line(surface, TEXT_X + TEXT_PAD,
                  TEXT_Y + TEXT_PAD + (int32_t)(i * TEXT_LINE_HEIGHT),
                  &lines[i], i == 0 ? RGB_TITLE
                                    : (i == TEXT_LINES - 1 ? RGB_TEXT_DIM
                                                           : RGB_TEXT));
        copy_text(panel->shown[i], lines[i].text);
    }
    panel->shown_valid = 1;

    /* 3. 拖尾：age 0 最新，颜色最亮。 */
    panel->drawn_count = 0;
    for (uint32_t age = 0; age < panel->trail_count; age++) {
        uint32_t index = (panel->trail_head + TRAIL_POINTS - 1 - age)
            % TRAIL_POINTS;
        int32_t x = panel->trail_x[index];
        int32_t y = panel->trail_y[index];
        fill_rect(surface, x - 1, y - 1, 3, 3, trail_rgb(age));
        panel->drawn_x[panel->drawn_count] = x;
        panel->drawn_y[panel->drawn_count] = y;
        panel->drawn_count++;
    }

    /* 4. 帧耗时 sparkline：第一次整块清掉（固件残留），之后每帧只推一列。 */
    if (!panel->graph_cleared) {
        fill_rect(surface, GRAPH_X, GRAPH_Y, GRAPH_WIDTH, GRAPH_HEIGHT,
                  RGB_BLACK);
        for (int32_t x = 0; x < GRAPH_WIDTH; x += 4)
            fill_rect(surface, GRAPH_X + x, GRAPH_Y + GRAPH_HEIGHT
                      - (int32_t)(GRAPH_HEIGHT * GRAPH_TARGET_US / GRAPH_SPAN_US),
                      2, 1, RGB_GRAPH_AXIS);
        panel->graph_cleared = 1;
    }
    /* 这一帧的绘制耗时（微秒）→ 一列柱；idle 时低、改动多时略高。 */
    panel->graph_last_us = (uint32_t)(((uint64_t)clock_ns() - render_start)
                                      / UINT64_C(1000));
    draw_graph_column(panel, panel->graph_last_us);
    panel->graph_index++;
    /*
     * 4. 光标十字。夹在屏幕边时闪烁：否则"输入还在来、光标不走"看起来像卡死
     *    （实测 mv 一直在涨，只是位置被夹住了）。Esc 回中间。
     */
    uint32_t cursor_rgb = RGB_CURSOR;
    if (panel->at_edge && ((now / UINT64_C(300000000)) % 2) == 0)
        cursor_rgb = RGB_TEXT_DIM;
    fill_rect(surface, panel->cursor_x - 7, panel->cursor_y - 1, 15, 3,
              cursor_rgb);
    fill_rect(surface, panel->cursor_x - 1, panel->cursor_y - 7, 3, 15,
              cursor_rgb);
    fill_rect(surface, panel->cursor_x - 2, panel->cursor_y - 2, 5, 5,
              RGB_CURSOR_CORE);
    panel->drawn_cursor_x = panel->cursor_x;
    panel->drawn_cursor_y = panel->cursor_y;
    panel->cursor_drawn = 1;

    panel->frames++;
    panel->last_frame_ns = now;
}

/* ---------------- 输入 sink ---------------- */

static int pointer_sink(void *context, const ones_ps2_event_t *event)
{
    fb_panel_t *panel = context;
    if (!panel || !event || event->kind != ONES_PS2_EVENT_KIND_POINTER)
        return -1;

    if (event->buttons != panel->buttons) {
        panel->button_edges++;
        panel->buttons = event->buttons;
    }
    if (event->dx == 0 && event->dy == 0)
        return 0;
    panel->moves++;

    /* 拖尾压的是"这次位移之前"的位置。 */
    panel->trail_x[panel->trail_head] = panel->cursor_x;
    panel->trail_y[panel->trail_head] = panel->cursor_y;
    panel->trail_head = (panel->trail_head + 1) % TRAIL_POINTS;
    if (panel->trail_count < TRAIL_POINTS)
        panel->trail_count++;

    int32_t x = panel->cursor_x + event->dx;
    int32_t y = panel->cursor_y - event->dy; /* IMPS/2 的 Y 向上为正 */
    int32_t xmax = (int32_t)panel->surface.width - 9;
    int32_t ymax = (int32_t)panel->surface.height - 9;
    /* 夹边是正常行为（真机上指针也走不出去），但要让"夹住了"看得见。 */
    panel->at_edge = x < 8 || y < 8 || x > xmax || y > ymax;
    if (x < 8)
        x = 8;
    if (y < 8)
        y = 8;
    if (x > xmax)
        x = xmax;
    if (y > ymax)
        y = ymax;
    panel->cursor_x = x;
    panel->cursor_y = y;
    return 0;
}

/*
 * 面板没有多行编辑：回车与 Tab 都落成可见间隔，退格删一个字符，超出宽度丢最旧的。
 * 这样"按键真的变成了文本"可以直接从画面上读，而不是靠计数推断。
 */
static void panel_typed_push(fb_panel_t *panel, char typed)
{
    if (typed == '\b') {
        if (panel->typed_len)
            panel->typed_len--;
        return;
    }
    if (typed == '\n' || typed == '\t')
        typed = ' ';
    if (panel->typed_len == sizeof(panel->typed)) {
        memmove(panel->typed, panel->typed + 1, sizeof(panel->typed) - 1);
        panel->typed_len--;
    }
    panel->typed[panel->typed_len++] = typed;
}

static int keyboard_sink(void *context, const ones_ps2_event_t *event)
{
    fb_panel_t *panel = context;
    if (!panel || !event || event->kind != ONES_PS2_EVENT_KIND_KEY)
        return -1;
    panel->key_events++;
    if (event->flags & ONES_PS2_EVENT_PRESSED) {
        panel->key_down++;
        if (ones_ps2_keymap_is_shift((uint16_t)event->code)) {
            panel->shift = 1;
        } else {
            char typed = 0;
            if (ones_ps2_keymap_ascii((uint16_t)event->code, panel->shift != 0,
                                      &typed))
                panel_typed_push(panel, typed);
        }
        /* Esc：把指针送回中间（解码器只认 WASD/空格/Enter/Esc/方向键）。 */
        panel->hist[panel->hist_count % 4] = (uint8_t)(event->code & 0xFF);
        panel->hist_count++;
        if (event->code == 0x76) {
            panel->cursor_x = (int32_t)panel->surface.width / 2;
            panel->cursor_y = (int32_t)panel->surface.height / 2;
            panel->at_edge = 0;
        }
    } else {
        panel->key_up++;
        if (ones_ps2_keymap_is_shift((uint16_t)event->code))
            panel->shift = 0;
    }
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
    return invoke(ZERO_EXPERIMENTAL_X86_64_SYSCALL_PIO_READ, (uint64_t)handle,
                  offset, width, 0, 0, 0);
}

static long pio_write(long handle, uint64_t offset, uint32_t width,
                      uint32_t value)
{
    return invoke(ZERO_EXPERIMENTAL_X86_64_SYSCALL_PIO_WRITE, (uint64_t)handle,
                  offset, width, value, 0, 0);
}

static long dispi_read_word(long grant, uint16_t index)
{
    if (pio_write(grant, DISPI_INDEX, 2, index) != 0)
        return -1;
    return pio_read(grant, DISPI_DATA, 2);
}

static long dispi_read_byte_pair(long grant, uint16_t index)
{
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

/* ---------------- 中断：一次投递读干缓冲 ---------------- */

/* irq_wait 的结果：有投递 / 这一轮没有 / 该 slot 还挂着上一次的 waiter。 */
#define WAIT_DELIVERED 1
#define WAIT_IDLE 0
#define WAIT_SLOT_BUSY 2

/*
 * 等待一次投递。deadline_ns 是单调时钟绝对值；nonblock 时传 0。
 *
 * -EBUSY 不是错误：grant IRQ 的 timeout 路径只结束 wait_operation，slot 上的
 * waiter 要等内核 reaper（空闲循环）跑过才摘掉。刚在同一个 slot 上超时过、
 * 又立刻重挂，就会拿到 -EBUSY。调用者的对策是换到另一路 slot 阻塞一次，
 * 让 CPU 真的空闲下来（见主循环）。把它当致命错误，面板会在第一个空闲 tick
 * 就停下（实测 main_status=0xb0）。
 */
static int irq_wait(long grant, uint64_t deadline, int nonblock)
{
    zero_experimental_resource_grant_irq_wait_request_t wait = {
        .size = sizeof(wait),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .flags = nonblock
            ? ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_WAIT_NONBLOCK : 0,
        .deadline_ns = deadline,
    };
    long waited = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_WAIT,
        (uint64_t)grant, (uint64_t)&wait, 0, 0, 0, 0);
    if (waited == 0)
        return WAIT_DELIVERED;
    if (waited == -SYSCALL_ETIMEDOUT || waited == -SYSCALL_EAGAIN)
        return WAIT_IDLE;
    if (waited == -SYSCALL_EBUSY)
        return WAIT_SLOT_BUSY;
    fail(160 + (uint64_t)(-waited));
}

/*
 * 读干控制器缓冲，按 AUX 位把字节分给指针/键盘。
 * 中断路径与每个 tick 都调用：中断丢一个边沿时，tick 还能把缓冲里剩的字节取走。
 */
static unsigned poll_controller(fb_panel_t *panel,
                                ones_ps2_controller_t *controller,
                                ones_ps2_pointer_t *pointer,
                                ones_ps2_keyboard_t *keyboard, int from_irq)
{
    unsigned taken_total = 0;
    for (unsigned i = 0; i < DRAIN_LIMIT; i++) {
        uint8_t byte = 0;
        int aux = 0;
        int taken = ones_ps2_take(controller, &byte, &aux);
        if (taken < 0)
            fail(155);
        if (taken == 0)
            break;
        taken_total++;
        if (aux) {
            (void)ones_ps2_pointer_byte(pointer, byte, pointer_sink, panel);
        } else {
            panel->key_bytes++;
            panel->last_scan = byte;
            panel->have_scan = 1;
            /*
             * 解码器只分帧，不按白名单过滤；键义在这一层之上（keymap.c）决定。
             */
            /*
             * 只有"非法帧"才算 noev。返回 0 是 0xF0/0xE0 这类前缀字节，属于正常分帧，
             * 把它算进来会让人以为按键被吃掉（m/q/z 现在都是有效事件）。
             */
            if (ones_ps2_keyboard_byte(keyboard, byte, keyboard_sink, panel)
                    < 0)
                panel->key_noev++;
        }
    }
    if (!from_irq && taken_total)
        panel->polled_bytes += taken_total;
    return taken_total;
}

/*
 * 读一条投递记录、读干控制器缓冲、ACK+REARM。count_keyboard 决定这次
 * 投递记在哪一列（两路 IRQ 共用一条 i8042 输出缓冲，字节按 AUX 位路由）。
 */
static void handle_delivery(fb_panel_t *panel, ones_ps2_controller_t *controller,
                            ones_ps2_pointer_t *pointer,
                            ones_ps2_keyboard_t *keyboard, long grant,
                            int keyboard_irq)
{
    zero_experimental_resource_grant_irq_delivery_t delivery;
    __builtin_memset(&delivery, 0, sizeof(delivery));
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_DELIVERY_READ,
            (uint64_t)grant, (uint64_t)&delivery, sizeof(delivery),
            0, 0, 0) != 0)
        fail(153);
    if (delivery.size != sizeof(delivery) || delivery.sequence == 0
            || delivery.flags != 0)
        fail(154);
    if (keyboard_irq)
        panel->deliveries_key++;
    else
        panel->deliveries_mouse++;
    /* coalesced 是"上次读取以来合并的投递数"；1 是正常值，多出来的是丢掉的边沿。 */
    if (delivery.coalesced > 1)
        panel->missed += delivery.coalesced - 1;

    poll_controller(panel, controller, pointer, keyboard, 1);

    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ACK, (uint64_t)grant,
            delivery.sequence, 0, ZERO_EXPERIMENTAL_DEVICE_IRQ_ACK_REARM,
            0, 0) != 0)
        fail(156);
    panel->acks++;
}

/* ---------------- 引导 ---------------- */

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    uint64_t t_entry = (uint64_t)clock_ns();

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
    if (mmio_map(fb_grant, 0, fb_length, FB_VA,
            ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ
                | ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_WRITE) != 0)
        fail(124);
    surface.base = (volatile unsigned char *)(uintptr_t)FB_VA;

    /* ---- 4. PS/2：两段 PIO + IRQ 1(键盘) + IRQ 12(指针) ---- */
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
    long keyboard_irq = create_grant(irq_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, PS2_KEYBOARD_IRQ, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK);
    if (keyboard_irq < 0)
        fail(143);
    long pointer_irq = create_grant(irq_space,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_IRQ, PS2_POINTER_IRQ, 1,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_IRQ_RIGHT_MASK);
    if (pointer_irq < 0)
        fail(144);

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
    ones_ps2_keyboard_t keyboard;
    __builtin_memset(&pointer, 0, sizeof(pointer));
    ones_ps2_keyboard_reset(&keyboard);
    /* 键鼠同主：AUX 打开、两路中断位都置、Set 2 直通。 */
    int init = ones_ps2_controller_init(&controller, &io,
        ONES_PS2_TARGET_KEYBOARD | ONES_PS2_TARGET_POINTER);
    if (init != 0)
        fail(150 + (uint64_t)(-init));
    if (ones_ps2_flush(&controller) != 0)
        fail(158);
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM, (uint64_t)keyboard_irq,
            0, 0, 0, 0, 0) != 0)
        fail(159);
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_IRQ_ARM, (uint64_t)pointer_irq,
            0, 0, 0, 0, 0) != 0)
        fail(159);

    /* ---- 5. 面板状态 ---- */
    fb_panel_t panel;
    __builtin_memset(&panel, 0, sizeof(panel));
    panel.surface = surface;
    panel.cursor_x = (int32_t)(surface.width / 2);
    /* 纵向起点放在下方四分点：拖尾落在黑底上，不压在文字面板上。 */
    panel.cursor_y = (int32_t)(surface.height * 3 / 4);
    panel.boot_ns = t_entry;

    /* 一次性清黑：固件 logo 不留在背景里，文字与拖尾都是我们的画面。 */
    fill_rect(&surface, 0, 0, (int32_t)surface.width,
              (int32_t)surface.height, RGB_BLACK);

    uint64_t now = (uint64_t)clock_ns();
    panel.ready_ns = now;
    panel.init_ns = now > t_entry ? now - t_entry : 0;
    render(&panel, now);

    /*
     * ---- 6. 主循环：等输入 → 到期重画；永不退出 ----
     *
     * 两路 IRQ 轮换着阻塞：grant IRQ 的 timeout 会把这个 slot 的 waiter 留在
     * 内核里，要等 reaper 跑过才摘。所以超时之后不能再在同一 slot 上重挂，
     * 而是换另一路阻塞到下一个 tick —— 那次阻塞让 CPU 空闲，reaper 顺手把
     * 上一路摘干净。delivery 路径会同步摘 waiter（先摘再唤醒），不需要轮换。
     */
    uint64_t next_tick = now + TICK_NS;
    int block_on_pointer = 1;
    for (;;) {
        long slot = block_on_pointer ? pointer_irq : keyboard_irq;
        int slot_is_keyboard = !block_on_pointer;
        long other = block_on_pointer ? keyboard_irq : pointer_irq;
        int other_is_keyboard = block_on_pointer;
        int touched = 0;

        int waited = irq_wait(slot, next_tick, 0);
        if (waited == WAIT_DELIVERED) {
            handle_delivery(&panel, &controller, &pointer, &keyboard,
                            slot, slot_is_keyboard);
            touched = 1;
        } else if (waited == WAIT_SLOT_BUSY) {
            /* 上一轮的 waiter 还没被摘掉：这轮换一路，别把它当失败。 */
            panel.slot_busy++;
            block_on_pointer = !block_on_pointer;
        } else {
            block_on_pointer = !block_on_pointer;
        }

        /*
         * 另一路永远非阻塞。两路共用一条 i8042 输出缓冲，一次投递读干之后，
         * 对方的投递记录可能还挂着（尤其键盘只在 tick 前被看见）。
         */
        if (irq_wait(other, 0, 1) == WAIT_DELIVERED) {
            handle_delivery(&panel, &controller, &pointer, &keyboard,
                            other, other_is_keyboard);
            touched = 1;
        }

        now = (uint64_t)clock_ns();
        /*
         * 每个 tick 都扫一遍缓冲：中断可能丢边沿（edge 触发的 IRQ 一旦被用掉，
         * 后续字节不会自己再举一次），只靠中断取字节会让鼠标永久停住。
         */
        if (poll_controller(&panel, &controller, &pointer, &keyboard, 0))
            touched = 1;
        if (now >= next_tick) {
            next_tick += TICK_NS;
            if (next_tick <= now)
                next_tick = now + TICK_NS;
            render(&panel, now);
        } else if (touched
                && now - panel.last_frame_ns >= MIN_FRAME_NS) {
            render(&panel, now);
        }
    }
}
