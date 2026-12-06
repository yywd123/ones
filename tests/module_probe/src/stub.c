/* 模块入口：用真库的 C ABI 建一个离屏终端，喂一行字，让它自己往缓冲区渲染。
 *
 * 实测 ABI（从 objdump 的 MALLOC/FREE 赋值反推并验证过）：整数参数顺序是
 * (display, font_buffer, malloc, free)，font_size 走 xmm0；MALLOC 从 rdx 取。
 *
 * 判据是"库把自己的字形画进了我们给的缓冲区"：渲染完数非背景像素。
 */
#include <zero/runtime.h>

#include "alloc.h"

/* 画布由 root 给：rdi = 画布虚拟地址，rsi = (宽 << 32) | 高。 */

typedef struct {
    uint64_t width;
    uint64_t height;
    unsigned *buffer;
    uint64_t pitch;
    unsigned char red_mask_size, red_mask_shift;
    unsigned char green_mask_size, green_mask_shift;
    unsigned char blue_mask_size, blue_mask_shift;
} terminal_display_t;

/* 与 host 上验证过的一致：非 embedded-font 变体，字体字节 + 长度显式传入。 */
/* 实测 ABI（objdump 对拍 host/bare-metal 两份 .a 得出）：bare-metal target 上
 * f32 参数走整数寄存器而不是 xmm，所以 font_size 要按位传：
 * (display, font_buffer, size, font_size_bits, malloc, free)。 */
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
        process_exit(0xf000u | (bytes & 0xfffu));   /* 分配失败：把请求量带出来 */
    return pointer;
}

static void library_release(void *pointer)
{
    ones_release(pointer);
}

/* 库的 panic 钩子（我们自己打补丁加进库里的）：把消息前 6 个字符 + 长度
 * 编进退出码，guest 里没有 printf，这是最便宜的一手。 */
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

__attribute__((noreturn)) void child_entry(unsigned long canvas, unsigned long geometry)
{
    uint32_t width = (uint32_t)(geometry >> 32);
    uint32_t height = (uint32_t)(geometry & 0xffffffffu);
    unsigned *framebuffer = (unsigned *)(uintptr_t)canvas;
    if (!framebuffer || !width || !height)
        process_exit(0x5e);
    ones_alloc_set_limit(256u << 20);   /* 先给足，量完再定默认值 */
    /* 先确认随模块进映像的字体字节确实是对的 */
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
    void *terminal = terminal_new(&display, module_font_start,
                                  (uint64_t)(module_font_end - module_font_start),
                                  font_size.as_bits, library_allocate, library_release);
    if (!terminal)
        process_exit(0x5b);
    if (terminal_rows(terminal) == 0)
        process_exit(0x5d);
    static const unsigned char text[] = "ones: third-party terminal, ring 3\n";
    terminal_process(terminal, text, sizeof(text) - 1);
    terminal_flush(terminal);
    uint64_t ink = 0;
    for (uint64_t i = 0; i < (uint64_t)width * height; i++)
        ink += framebuffer[i] != framebuffer[0];
    process_exit(ink ? 0x5a : 0x5c);
}
