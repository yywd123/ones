/* Host 侧检查：把真库当普通静态库链进一个 Linux 进程，量它的分配行为。
 * 这里没有内核、没有 ring 3，只有一个 display 缓冲和 malloc/free——用来把
 * "库自己的问题"和"我们的装载/分配器的问题"分开。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

typedef struct {
    unsigned long width;
    unsigned long height;
    unsigned *buffer;
    unsigned long pitch;
    unsigned char red_mask_size, red_mask_shift;
    unsigned char green_mask_size, green_mask_shift;
    unsigned char blue_mask_size, blue_mask_shift;
} display_t;

extern void *terminal_new(const display_t *display, const void *font_buffer,
                          unsigned long font_buffer_size, float font_size,
                          void *(*allocate)(unsigned long), void (*release)(void *));
extern void terminal_process(void *terminal, const unsigned char *data, unsigned long length);
extern void terminal_flush(void *terminal);
extern unsigned long terminal_rows(void *terminal);

/* 库的 panic 走高地址的钩子（我们给库打的调试补丁）。 */
void ones_panic_sink(const unsigned char *bytes, unsigned long length)
{
    fprintf(stderr, "rust panic: %.*s\n", (int)length, bytes);
    abort();
}

static unsigned long allocs, frees, live, peak, biggest, big_count;

static void *counted_allocate(unsigned long bytes)
{
    allocs++;
    live += bytes;
    if (live > peak) peak = live;
    if (bytes > biggest) biggest = bytes;
    if (bytes > 65536) big_count++;
    return malloc(bytes ? bytes : 1);
}

static void counted_release(void *pointer)
{
    if (!pointer) return;
    frees++;
    live -= malloc_usable_size(pointer);
    free(pointer);
}

int main(void)
{
    static unsigned framebuffer[320 * 200];
    const display_t display = {
        .width = 320, .height = 200, .buffer = framebuffer, .pitch = 320 * 4u,
        .red_mask_size = 8, .red_mask_shift = 16,
        .green_mask_size = 8, .green_mask_shift = 8,
        .blue_mask_size = 8, .blue_mask_shift = 0,
    };

    FILE *font = fopen("/tmp/libos-terminal/fonts/FiraCodeNotoSans.woff2", "rb");
    if (!font) { perror("font"); return 2; }
    static unsigned char font_bytes[4 << 20];
    size_t font_size = fread(font_bytes, 1, sizeof(font_bytes), font);
    fclose(font);
    printf("font bytes=%zu\n", font_size);

    void *terminal = terminal_new(&display, font_bytes, font_size, 16.0f,
                                  counted_allocate, counted_release);
    printf("terminal=%p rows=%lu\n", terminal,
           (unsigned long)terminal_rows(terminal));
    if (!terminal) return 3;

    const char *text = "ones: third-party terminal, host check\n";
    terminal_process(terminal, (const unsigned char *)text, strlen(text));
    terminal_flush(terminal);

    unsigned long ink = 0;
    for (unsigned i = 0; i < 320u * 200u; i++)
        ink += framebuffer[i] != 0;
    printf("ink=%lu allocs=%lu frees=%lu live=%lu peak=%lu biggest=%lu big=%lu\n",
           ink, allocs, frees, live, peak, biggest, big_count);
    return ink ? 0 : 4;
}
