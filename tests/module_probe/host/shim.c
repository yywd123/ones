#include "host_shim.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

/* 把内核的三个原语用 mmap 模拟：句柄 -> 大小表。 */
struct { uint64_t handle; uint64_t size; } handles[512];
static unsigned handle_count;

int64_t zero_memory_create(uint64_t size, uint64_t rights, uint64_t flags)
{
    (void)rights; (void)flags;
    void *base = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return -1;
    if (handle_count >= sizeof(handles)/sizeof(handles[0])) return -1;
    handles[handle_count].handle = (uint64_t)(uintptr_t)base;
    handles[handle_count].size = size;
    handle_count++;
    return (int64_t)(uintptr_t)base;
}

int64_t zero_memory_map(uint64_t memory, uintptr_t address, uint64_t protections)
{
    (void)protections;
    uint64_t size = 0;
    for (unsigned i = 0; i < handle_count; i++)
        if (handles[i].handle == memory) size = handles[i].size;
    if (!size) return -1;
    void *mapped = mmap((void *)address, (size_t)size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapped == MAP_FAILED) return -1;
    if ((uintptr_t)mapped != address) { munmap(mapped, size); return -1; }
    munmap((void *)(uintptr_t)memory, size);
    for (unsigned i = 0; i < handle_count; i++)
        if (handles[i].handle == memory) handles[i].handle = address;
    return 0;
}

int64_t zero_syscall6(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (number == SYSCALL_MEMORY_UNMAP) {
        uint64_t size = 0;
        for (unsigned i = 0; i < handle_count; i++)
            if (handles[i].handle == a0) { size = handles[i].size; handles[i].handle = 0; }
        if (!size) return -1;
        return munmap((void *)(uintptr_t)a0, size) ? -1 : 0;
    }
    return 0;   /* CAP_CLOSE 在 host 上什么都不用做 */
}

void process_exit(uint64_t status)
{
    fprintf(stderr, "process_exit(0x%llx)\n", (unsigned long long)status);
    exit(1);
}
