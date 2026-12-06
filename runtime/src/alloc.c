#include "alloc.h"

#include <stddef.h>

#include <zero/runtime.h>

#define ALLOC_VA_BASE UINT64_C(0x10000000)
#define ALLOC_CHUNK_BYTES UINT64_C(0x100000)        /* 1 MiB：小块从这块里切 */
#define ALLOC_BIG_BYTES UINT64_C(0x10000)           /* >64 KiB 单独一个对象 */
#define ALLOC_DEFAULT_LIMIT UINT64_C(0x4000000)     /* 64 MiB 软上限 */
#define ALLOC_SMALL_HEADER UINT64_C(16)
#define ALLOC_BIG_HEADER UINT64_C(48)
#define ALLOC_MAGIC_SMALL UINT32_C(0x4d534c41)      /* "ALSM" */
#define ALLOC_MAGIC_BIG UINT32_C(0x42474c41)        /* "ALGB" */
#define ALLOC_MAGIC_TRAILER UINT32_C(0x54524c41)    /* "ALRT"：大块 ptr 前 16 字节 */
#define ALLOC_CLASSES 13u

/* 小块的类：16 B 起翻倍到 64 KiB。free 之后按类挂回链表复用，
 * 库反复分配/释放同一尺寸时不会把 chunk 吃光。 */
static const uint64_t class_bytes[ALLOC_CLASSES] = {
    16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536,
};

typedef struct {
    uint32_t magic;
    uint32_t reserved;
    uint64_t bytes;
} small_header_t;

typedef struct {
    uint32_t magic;
    uint32_t reserved;
    uint64_t bytes;
    uint64_t memory;
    uint64_t map_base;
    uint64_t map_len;
} big_header_t;

typedef struct {
    uint32_t magic;
    uint32_t reserved;
} trailer_t;

static uint64_t next_va = ALLOC_VA_BASE;
static uint64_t chunk_cursor;
static uint64_t chunk_end;
static void *free_lists[ALLOC_CLASSES];
static ones_alloc_stats_t stats = { .limit = ALLOC_DEFAULT_LIMIT };
static uint64_t ignored_frees;
static uint64_t allocs;
static uint64_t frees;
static uint64_t max_request;

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static int reserve(uint64_t bytes, uint64_t va, uint64_t *out_memory)
{
    if (stats.committed > stats.limit || bytes > stats.limit - stats.committed)
        return -1;   /* 软上限：策略在这一层，超了就明说没有 */
    int64_t memory = zero_memory_create(bytes, CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0);
    if (memory < 0)
        return -1;
    if (zero_memory_map((uint64_t)memory, va, MEMORY_PROT_READ | MEMORY_PROT_WRITE)) {
        (void)zero_syscall6(SYSCALL_CAP_CLOSE, (uint64_t)memory, 0, 0, 0, 0, 0);
        return -1;
    }
    stats.committed += bytes;
    stats.chunks += 1;
    *out_memory = (uint64_t)memory;
    return 0;
}

static void *allocate_big(uint64_t bytes, uint64_t alignment)
{
    uint64_t va = align_up(next_va, ZERO_PAGE_SIZE);
    uint64_t payload = align_up(va + ALLOC_BIG_HEADER, alignment);
    uint64_t map_len = align_up(payload + bytes - va, ZERO_PAGE_SIZE);
    uint64_t memory = 0;
    if (reserve(map_len, va, &memory))
        return NULL;
    big_header_t *header = (big_header_t *)(payload - ALLOC_BIG_HEADER);
    header->magic = ALLOC_MAGIC_BIG;
    header->reserved = 0;
    header->bytes = bytes;
    header->memory = memory;
    header->map_base = va;
    header->map_len = map_len;
    trailer_t *trailer = (trailer_t *)(payload - ALLOC_SMALL_HEADER);
    trailer->magic = ALLOC_MAGIC_TRAILER;
    trailer->reserved = 0;
    next_va = va + map_len;
    stats.in_use += bytes;
    if (stats.in_use > stats.peak_in_use)
        stats.peak_in_use = stats.in_use;
    return (void *)payload;
}

void *ones_allocate(uint64_t bytes, uint64_t alignment)
{
    allocs++;
    if (alignment < 16)
        alignment = 16;
    if (alignment & (alignment - 1))
        return NULL;
    if (bytes == 0)
        bytes = 1;
    stats.requested += bytes;
    if (bytes > max_request)
        max_request = bytes;

    if (bytes > ALLOC_BIG_BYTES || alignment > 16)
        return allocate_big(bytes, alignment);

    uint32_t class_index = 0;
    while (class_index + 1 < ALLOC_CLASSES && class_bytes[class_index] < bytes)
        class_index++;

    void *block = free_lists[class_index];
    if (block) {
        free_lists[class_index] = *(void **)block;
        stats.in_use += bytes;
        if (stats.in_use > stats.peak_in_use)
            stats.peak_in_use = stats.in_use;
        return block;
    }

    uint64_t need = class_bytes[class_index];
    uint64_t start = align_up(chunk_cursor + ALLOC_SMALL_HEADER, 16);
    if (start + need > chunk_end) {
        uint64_t va = align_up(next_va, ZERO_PAGE_SIZE);
        uint64_t memory = 0;
        if (reserve(ALLOC_CHUNK_BYTES, va, &memory))
            return NULL;
        next_va = va + ALLOC_CHUNK_BYTES;
        chunk_cursor = va;
        chunk_end = va + ALLOC_CHUNK_BYTES;
        start = align_up(chunk_cursor + ALLOC_SMALL_HEADER, 16);
    }
    small_header_t *header = (small_header_t *)(start - ALLOC_SMALL_HEADER);
    header->magic = ALLOC_MAGIC_SMALL;
    header->reserved = 0;
    header->bytes = need;
    chunk_cursor = start + need;
    stats.in_use += bytes;
    if (stats.in_use > stats.peak_in_use)
        stats.peak_in_use = stats.in_use;
    return (void *)start;
}

void ones_release(void *pointer)
{
    /* 我们只从 ALLOC_VA_BASE 之上发指针；低地址的 free 说明调用方给的
     * 不是我们的指针，读它的头会直接 #PF。 */
    frees++;
    if ((uint64_t)pointer < ALLOC_VA_BASE) {
        ignored_frees++;
        return;
    }
    small_header_t *small = (small_header_t *)((uint64_t)pointer - ALLOC_SMALL_HEADER);
    if (small->magic == ALLOC_MAGIC_SMALL) {
        stats.in_use -= small->bytes;
        uint32_t class_index = 0;
        while (class_index + 1 < ALLOC_CLASSES && class_bytes[class_index] < small->bytes)
            class_index++;
        *(void **)pointer = free_lists[class_index];
        free_lists[class_index] = pointer;
        return;
    }
    trailer_t *trailer = (trailer_t *)small;
    if (trailer->magic != ALLOC_MAGIC_TRAILER) {
        ignored_frees++;
        return;   /* 不是我们发出去的指针：不动它，也不崩 */
    }
    big_header_t *header = (big_header_t *)((uint64_t)pointer - ALLOC_BIG_HEADER);
    if (header->magic != ALLOC_MAGIC_BIG)
        return;
    stats.in_use -= header->bytes;
    /* 先抹掉标记再解映射：反过来的话下一次 free 会读到一个已经不在的页。 */
    uint64_t memory = header->memory;
    uint64_t map_len = header->map_len;
    header->magic = 0;
    trailer->magic = 0;
    (void)zero_syscall6(SYSCALL_MEMORY_UNMAP, memory, 0, 0, 0, 0, 0);
    (void)zero_syscall6(SYSCALL_CAP_CLOSE, memory, 0, 0, 0, 0, 0);
    stats.committed -= map_len;
}

void ones_alloc_set_limit(uint64_t bytes)
{
    stats.limit = bytes;
}

void ones_alloc_get_stats(ones_alloc_stats_t *out)
{
    if (out)
        *out = stats;
}
