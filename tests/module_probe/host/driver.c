#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "alloc.h"
#include "host_shim.h"

typedef struct {
    unsigned long width, height; unsigned *buffer; unsigned long pitch;
    unsigned char rs, rsh, gs, gsh, bs, bsh;
} display_t;

extern void *terminal_new(const display_t *, const void *, unsigned long, float,
                          void *(*)(unsigned long), void (*)(void *));
extern void terminal_process(void *, const unsigned char *, unsigned long);
extern void terminal_flush(void *);
extern unsigned long terminal_rows(void *);

void ones_panic_sink(const unsigned char *bytes, unsigned long length)
{
    fprintf(stderr, "rust panic: %.*s\n", (int)length, bytes);
    abort();
}

static void *adapter_allocate(unsigned long bytes) { return ones_allocate(bytes, 16); }
static void adapter_release(void *pointer) { ones_release(pointer); }

int main(void)
{
    static unsigned framebuffer[320 * 200];
    const display_t display = { 320, 200, framebuffer, 320 * 4u,
                                8, 16, 8, 8, 8, 0 };
    FILE *font = fopen("/tmp/libos-terminal/fonts/FiraCodeNotoSans.woff2", "rb");
    if (!font) { perror("font"); return 2; }
    static unsigned char font_bytes[4 << 20];
    size_t font_size = fread(font_bytes, 1, sizeof(font_bytes), font);
    fclose(font);
    ones_alloc_set_limit(256u << 20);

    void *terminal = terminal_new(&display, font_bytes, font_size, 16.0f,
                                  adapter_allocate, adapter_release);
    ones_alloc_stats_t stats;
    ones_alloc_get_stats(&stats);
    printf("terminal=%p rows=%lu\n", terminal, (unsigned long)terminal_rows(terminal));
    printf("requested=%llu committed=%llu in_use=%llu peak=%llu chunks=%llu\n",
           (unsigned long long)stats.requested, (unsigned long long)stats.committed,
           (unsigned long long)stats.in_use, (unsigned long long)stats.peak_in_use,
           (unsigned long long)stats.chunks);
    if (!terminal) return 3;
    const char *text = "ones: third-party terminal, host alloc check\n";
    terminal_process(terminal, (const unsigned char *)text, strlen(text));
    terminal_flush(terminal);
    unsigned long ink = 0;
    for (unsigned i = 0; i < 320u * 200u; i++) ink += framebuffer[i] != 0;
    ones_alloc_get_stats(&stats);
    printf("ink=%lu committed=%llu in_use=%llu peak=%llu\n", ink,
           (unsigned long long)stats.committed, (unsigned long long)stats.in_use,
           (unsigned long long)stats.peak_in_use);
    return ink ? 0 : 4;
}
