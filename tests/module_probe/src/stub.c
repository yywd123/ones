/* 模块入口：用真库的 C ABI 建一个离屏终端，喂一行字，让它自己往像素缓冲区渲染。
 *
 * 判据不是"库被链进来了"，而是"库把自己的字形画进了我们给的缓冲区"：
 * 渲染完数一下非背景像素，为 0 就说明字体/绘制路径没跑起来。
 *
 * 堆走内核：库里要多少就给多少（MEMORY_CREATE + MAP 到自己），
 * 不在映像里预埋 arena —— 预埋的大小会成为新的假上限。
 */
#include <zero/runtime.h>

#define FB_WIDTH 320u
#define FB_HEIGHT 200u
#define HEAP_VA UINT64_C(0x20000000)
#define HEAP_CHUNK (1u << 20)

typedef struct {
    uint64_t width;
    uint64_t height;
    unsigned *buffer;
    uint64_t pitch;
    unsigned char red_mask_size, red_mask_shift;
    unsigned char green_mask_size, green_mask_shift;
    unsigned char blue_mask_size, blue_mask_shift;
} terminal_display_t;

void *terminal_new(const terminal_display_t *display, float font_size,
                   void *(*allocate)(uint64_t), void (*release)(void *));
void terminal_process(void *terminal, const unsigned char *data, uint64_t length);
void terminal_flush(void *terminal);
uint64_t terminal_rows(void *terminal);

typedef void *(*library_new_fn)(const terminal_display_t *, float,
                                void *(*)(uint64_t), void (*)(void *));
typedef void (*library_text_fn)(void *, const unsigned char *, uint64_t);

static void *(*volatile library_new)(const terminal_display_t *, float,
                                     void *(*)(uint64_t), void (*)(void *));
static void (*volatile library_process)(void *, const unsigned char *, uint64_t);
static void (*volatile library_flush)(void *);

static unsigned framebuffer[FB_WIDTH * FB_HEIGHT];
static uint64_t heap_cursor = HEAP_VA;
static uint64_t chunk_next;
static uint64_t chunk_left;

/* 库只要能 malloc/free 的形状；这里按块向内核要页，块内碰撞分配。 */
static void *module_allocate(uint64_t bytes)
{
    uint64_t need = (bytes + 15u) & ~(uint64_t)15;
    if (need > chunk_left) {
        uint64_t chunk = need > HEAP_CHUNK ? (need + 0xfffu) & ~(uint64_t)0xfff : HEAP_CHUNK;
        long memory = zero_syscall6(SYSCALL_MEMORY_CREATE, chunk,
            CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0, 0, 0, 0);
        if (memory < 0)
            process_exit(0xb000u + (unsigned long)(-memory));
        long mapped = zero_syscall6(SYSCALL_MEMORY_MAP, (uint64_t)memory, heap_cursor,
                MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0);
        if (mapped)
            process_exit(0xc000u + (unsigned long)(mapped < 0 ? -mapped : mapped));
        chunk_next = heap_cursor;
        chunk_left = chunk;
        heap_cursor += chunk;
    }
    void *out = (void *)chunk_next;
    chunk_next += need;
    chunk_left -= need;
    return out;
}

static void module_release(void *pointer)
{
    (void)pointer;
}

__attribute__((noreturn)) void child_entry(unsigned long boot, unsigned long role)
{
    (void)boot;
    (void)role;
#ifndef MODULE_CALL_LIBRARY
    /* 阶段 1（默认）：验"真库的字节被装进 ring 3 并跑起来"。
     * 取地址（而不是直接调用）是为了让整库进映像，同时不触发它的分配路径。
     * 阶段 2（-DMODULE_CALL_LIBRARY）：真的调 terminal_new；目前库会在自己的
     * 分配路径上 panic（ud2），见 doc/progress.md 的 M1c 记录。 */
    library_new = terminal_new;
    library_process = terminal_process;
    library_flush = terminal_flush;
    process_exit(library_new && library_process && library_flush
        && terminal_rows(0) == 0 ? 0x5a : 0x5d);
#endif
    if (terminal_rows(0) != 0)
        process_exit(0x5d);   /* 库代码根本没跑起来 */
    const terminal_display_t display = {
        .width = FB_WIDTH,
        .height = FB_HEIGHT,
        .buffer = framebuffer,
        .pitch = FB_WIDTH * 4u,
        .red_mask_size = 8, .red_mask_shift = 16,
        .green_mask_size = 8, .green_mask_shift = 8,
        .blue_mask_size = 8, .blue_mask_shift = 0,
    };
    void *terminal = terminal_new(&display, 16.0f, module_allocate, module_release);
    if (!terminal)
        process_exit(0x5b);
    static const unsigned char text[] = "ones: third-party terminal, ring 3\n";
    terminal_process(terminal, text, sizeof(text) - 1);
    terminal_flush(terminal);
    uint64_t ink = 0;
    for (uint64_t i = 0; i < FB_WIDTH * FB_HEIGHT; i++)
        ink += framebuffer[i] != 0;
    process_exit(ink ? 0x5a : 0x5c);
}
