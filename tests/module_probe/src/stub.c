/* 模块入口：用真库的 C ABI 建一个离屏终端，喂一行字，让它自己往缓冲区渲染。
 *
 * 实测 ABI（从 objdump 的 MALLOC/FREE 赋值反推并验证过）：整数参数顺序是
 * (display, font_buffer, malloc, free)，font_size 走 xmm0；MALLOC 从 rdx 取。
 *
 * 判据是"库把自己的字形画进了我们给的缓冲区"：渲染完数非背景像素。
 */
#include <zero/runtime.h>

#include "alloc.h"

#define FB_WIDTH 320u
#define FB_HEIGHT 200u

typedef struct {
    uint64_t width;
    uint64_t height;
    unsigned *buffer;
    uint64_t pitch;
    unsigned char red_mask_size, red_mask_shift;
    unsigned char green_mask_size, green_mask_shift;
    unsigned char blue_mask_size, blue_mask_shift;
} terminal_display_t;

void *terminal_new(const terminal_display_t *display, const void *font_buffer,
                   void *(*allocate)(uint64_t), void (*release)(void *),
                   float font_size);
void terminal_process(void *terminal, const unsigned char *data, uint64_t length);
void terminal_flush(void *terminal);
uint64_t terminal_rows(void *terminal);

extern const unsigned char module_font_start[];
extern const unsigned char module_font_end[];

static unsigned framebuffer[FB_WIDTH * FB_HEIGHT];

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

__attribute__((noreturn)) void child_entry(unsigned long boot, unsigned long role)
{
    (void)boot;
    (void)role;
    (void)module_font_end;
    const terminal_display_t display = {
        .width = FB_WIDTH,
        .height = FB_HEIGHT,
        .buffer = framebuffer,
        .pitch = FB_WIDTH * 4u,
        .red_mask_size = 8, .red_mask_shift = 16,
        .green_mask_size = 8, .green_mask_shift = 8,
        .blue_mask_size = 8, .blue_mask_shift = 0,
    };
    void *terminal = terminal_new(&display, module_font_start, library_allocate,
                                  library_release, 16.0f);
    if (!terminal)
        process_exit(0x5b);
    if (terminal_rows(terminal) != FB_HEIGHT)
        process_exit(0x5d);
    static const unsigned char text[] = "ones: third-party terminal, ring 3\n";
    terminal_process(terminal, text, sizeof(text) - 1);
    terminal_flush(terminal);
    uint64_t ink = 0;
    for (uint64_t i = 0; i < FB_WIDTH * FB_HEIGHT; i++)
        ink += framebuffer[i] != 0;
    process_exit(ink ? 0x5a : 0x5c);
}
