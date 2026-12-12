/* 面板模块：ring 3 里跑真终端库，终端当 root 的状态显示面。
 *
 * 键盘字节由 root 从 i8042 取到共享环里，这里只数清楚收到了多少、最近一个扫描码
 * 是什么，然后定期把真实计数器重画成几行字。
 *
 * 现在没有 shell 也没有 pty：库的 terminal_handle_keyboard 只负责把按键写进 pty，
 * 回显与行编辑是 shell 的事。所以这一版不假装输入，等真的有了 pty 和 shell 再把
 * 按键接过去——那时屏幕上的字符才是真语义，而不是我们替 shell 造的形状。
 *
 * 入口参数：rdi = (宽 << 32) | 高，rsi = 控制页地址；画布固定映射在 CANVAS_VA。
 */
#include <zero/runtime.h>

#include "alloc.h"

#define CANVAS_VA 0x30000000ul
#define RING_CAPACITY 256u
#define REFRESH_MS 200u

typedef struct {
    uint64_t width;
    uint64_t height;
    unsigned *buffer;
    uint64_t pitch;
    unsigned char red_mask_size, red_mask_shift;
    unsigned char green_mask_size, green_mask_shift;
    unsigned char blue_mask_size, blue_mask_shift;
} terminal_display_t;

/* head/tail 是按键流；forwarded/polls/uptime_ms 是 root 侧观测到的事实，模块只读。 */
typedef struct {
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile uint32_t stop;
    volatile uint32_t dirty;
    volatile uint32_t forwarded;
    volatile uint32_t polls;
    volatile uint32_t uptime_ms;
    volatile uint32_t log_head;
    volatile uint32_t log_tail;
    uint8_t data[RING_CAPACITY];
    char log[2048];
} panel_control_t;

/* 实测 ABI：bare-metal target 上 f32 走整数寄存器，字号按位传。 */
void *terminal_new(const terminal_display_t *display, const void *font_buffer,
                   uint64_t font_buffer_size, uint32_t font_size_bits,
                   void *(*allocate)(uint64_t), void (*release)(void *));
void terminal_process(void *terminal, const unsigned char *data, uint64_t length);
void terminal_flush(void *terminal);
uint64_t terminal_rows(void *terminal);

extern const unsigned char module_font_start[];
extern const unsigned char module_font_end[];

static void *library_allocate(uint64_t bytes)
{
    void *pointer = ones_allocate(bytes, 16);
    if (!pointer)
        process_exit(0xf000u | (bytes & 0xfffu));
    return pointer;
}

static void library_release(void *pointer)
{
    ones_release(pointer);
}

#ifndef PANIC_OFFSET
#define PANIC_OFFSET 0
#endif

__attribute__((noreturn)) void ones_panic_sink(const unsigned char *bytes,
                                                uint64_t length)
{
    uint64_t code = 0;
    for (uint64_t index = 0; index < 6; index++) {
        uint64_t at = PANIC_OFFSET + index;
        code = (code << 8) | (at < length ? bytes[at] : 0u);
    }
    process_exit((length << 48) | code);
}

/* ---- 极简格式化：guest 里没有 libc，够画状态就停 ---- */
typedef struct {
    char text[512];
    unsigned length;
} line_t;

static void put_text(line_t *line, const char *text)
{
    while (*text && line->length < sizeof(line->text) - 1)
        line->text[line->length++] = *text++;
}

static void put_char(line_t *line, char value)
{
    if (line->length < sizeof(line->text) - 1)
        line->text[line->length++] = value;
}

static void put_dec(line_t *line, uint64_t value)
{
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value);
    while (count)
        put_char(line, digits[--count]);
}

static void put_hex(line_t *line, uint64_t value, unsigned width)
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned shift = width * 4; shift; shift -= 4)
        put_char(line, digits[(value >> (shift - 4)) & 0xfu]);
}

/* 毫秒 -> "3.2s" */
static void put_secs(line_t *line, uint64_t milli)
{
    put_dec(line, milli / 1000u);
    put_char(line, '.');
    put_dec(line, (milli % 1000u) / 100u);
    put_char(line, 's');
}

/* 字节 -> "12KB" / "1.2MB" */
static void put_bytes(line_t *line, uint64_t bytes)
{
    if (bytes < 1024u * 1024u) {
        put_dec(line, bytes / 1024u);
        put_text(line, "KB");
        return;
    }
    uint64_t tenths = bytes * 10u / (1024u * 1024u);
    put_dec(line, tenths / 10u);
    put_char(line, '.');
    put_dec(line, tenths % 10u);
    put_text(line, "MB");
}

/* 模块没有串口能力，日志写进共享页，root 负责倒到 COM2。 */
static void log_text(panel_control_t *control, const char *text)
{
    uint32_t head = control->log_head;
    while (*text) {
        if (head - __atomic_load_n(&control->log_tail, __ATOMIC_ACQUIRE) >= 2048u)
            return;
        control->log[head % 2048u] = *text++;
        head++;
    }
    __atomic_store_n(&control->log_head, head, __ATOMIC_RELEASE);
}

static void log_dec(panel_control_t *control, uint64_t value)
{
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value);
    while (count)
        log_text(control, (char[]){ digits[--count], 0 });
}

static void log_hex(panel_control_t *control, uint64_t value, unsigned digits)
{
    static const char table[] = "0123456789abcdef";
    for (unsigned shift = digits * 4; shift; shift -= 4)
        log_text(control, (char[]){ table[(value >> (shift - 4)) & 0xfu], 0 });
}

static uint64_t g_handled;
static uint64_t g_last_scan;
static uint64_t g_drawn_uptime;

static void refresh(void *terminal, const panel_control_t *control,
                    uint32_t width, uint32_t height)
{
    ones_alloc_stats_t stats;
    ones_alloc_get_stats(&stats);

    uint32_t uptime = __atomic_load_n(&control->uptime_ms, __ATOMIC_ACQUIRE);
    line_t line;
    line.length = 0;
    /* 回左上角重画：屏幕上每个数字都是一次真实读数的快照，不是估算。 */
    put_text(&line, "\x1b[H\x1b[2J");
    put_text(&line, "ones panel  ");
    put_dec(&line, width);
    put_char(&line, 'x');
    put_dec(&line, height);
    put_text(&line, "  rows ");
    put_dec(&line, terminal_rows(terminal));
    put_text(&line, "\r\n");

    put_text(&line, "up ");
    put_secs(&line, uptime);
    put_text(&line, "  forwarded ");
    put_dec(&line, __atomic_load_n(&control->forwarded, __ATOMIC_ACQUIRE));
    put_text(&line, "B  handled ");
    put_dec(&line, g_handled);
    put_text(&line, "B  polls ");
    put_dec(&line, __atomic_load_n(&control->polls, __ATOMIC_ACQUIRE));
    put_text(&line, "\r\n");

    put_text(&line, "kbd last scan=");
    put_hex(&line, g_last_scan, 2);
    put_text(&line, "  set 2  passthrough\r\n");

    put_text(&line, "mem req ");
    put_bytes(&line, stats.requested);
    put_text(&line, "  commit ");
    put_bytes(&line, stats.committed);
    put_text(&line, "  inuse ");
    put_bytes(&line, stats.in_use);
    put_text(&line, "  peak ");
    put_bytes(&line, stats.peak_in_use);
    put_text(&line, "  chunks ");
    put_dec(&line, stats.chunks);
    put_text(&line, "\r\n");

    put_text(&line, "> ");
    terminal_process(terminal, (const unsigned char *)line.text, line.length);
    terminal_flush(terminal);
    g_drawn_uptime = uptime;
}

__attribute__((noreturn)) void child_entry(unsigned long geometry,
                                           unsigned long control_address)
{
    uint32_t width = (uint32_t)(geometry >> 32);
    uint32_t height = (uint32_t)(geometry & 0xffffffffu);
    unsigned *framebuffer = (unsigned *)(uintptr_t)CANVAS_VA;
    panel_control_t *control = (panel_control_t *)(uintptr_t)control_address;
    if (!width || !height || !control)
        process_exit(0x5e);
    log_text(control, "m: enter w=");
    log_dec(control, width);
    log_text(control, " h=");
    log_dec(control, height);
    log_text(control, " ctrl=");
    log_hex(control, (uint64_t)(uintptr_t)control, 9);
    log_text(control, "\n");
#ifdef PANEL_CANVAS_PROBE
    /* 证人：整块画布写一遍再退出（0x77）。用来分辨"映射不完整"和"库写坏"，
     * 已经用过一次并证明映射是完整的，平时别开。 */
    for (uint64_t index = 0; index < (uint64_t)width * height; index++)
        framebuffer[index] = 0x00550000u;
    process_exit(0x77);
#endif

    ones_alloc_set_limit(256u << 20);

    uint64_t font_bytes = (uint64_t)(module_font_end - module_font_start);
    if (font_bytes < 1024)
        process_exit(0x9000u | (font_bytes & 0xfff));
    const terminal_display_t display = {
        .width = width,
        .height = height,
        .buffer = framebuffer,
        .pitch = (uint64_t)width * 4u,
        .red_mask_size = 8, .red_mask_shift = 16,
        .green_mask_size = 8, .green_mask_shift = 8,
        .blue_mask_size = 8, .blue_mask_shift = 0,
    };
    union { float as_float; uint32_t as_bits; } font_size = { .as_float = 16.0f };
    log_text(control, "m: font=");
    log_dec(control, font_bytes);
    log_text(control, " canvas=");
    log_hex(control, (uint64_t)(uintptr_t)framebuffer, 9);
    log_text(control, " new...\n");
    void *terminal = terminal_new(&display, module_font_start, font_bytes,
                                  font_size.as_bits, library_allocate,
                                  library_release);
    log_text(control, "m: new done ptr=");
    log_hex(control, (uint64_t)(uintptr_t)terminal, 9);
    log_text(control, " rows=");
    log_dec(control, terminal ? terminal_rows(terminal) : 0);
    log_text(control, "\n");
    if (!terminal)
        process_exit(0x5b);
    if (terminal_rows(terminal) == 0)
        process_exit(0x5d);

    log_text(control, "m: refresh...\n");
    refresh(terminal, control, width, height);
    log_text(control, "m: refresh done\n");
    __atomic_store_n(&control->dirty, 1u, __ATOMIC_RELEASE);

    for (;;) {
        if (__atomic_load_n(&control->stop, __ATOMIC_ACQUIRE))
            break;
        uint32_t tail = control->tail;
        uint32_t head = __atomic_load_n(&control->head, __ATOMIC_ACQUIRE);
        int consumed = 0;
        while (tail != head) {
            uint8_t byte = control->data[tail % RING_CAPACITY];
            tail++;
            g_handled++;
            consumed = 1;
            if (!(byte & 0x80) && byte != 0xe0)   /* 只记 make 码，断码与前缀跳过 */
                g_last_scan = byte;
        }
        __atomic_store_n(&control->tail, tail, __ATOMIC_RELEASE);

        uint32_t uptime = __atomic_load_n(&control->uptime_ms, __ATOMIC_ACQUIRE);
        if (consumed || uptime - g_drawn_uptime >= REFRESH_MS) {
            refresh(terminal, control, width, height);
            __atomic_store_n(&control->dirty, 1u, __ATOMIC_RELEASE);
        }
        __asm__ volatile("pause");
    }

    refresh(terminal, control, width, height);
    process_exit(0x5a);
}
