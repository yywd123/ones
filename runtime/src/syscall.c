/* ones 自己的极简 syscall 运行时；不把 Zero 的 runtime 源复制进来。 */
#include <stddef.h>
#include <stdint.h>

int64_t zero_syscall6(uint64_t number, uint64_t argument0,
        uint64_t argument1, uint64_t argument2, uint64_t argument3,
        uint64_t argument4, uint64_t argument5)
{
    register uint64_t r10 asm("r10") = argument3;
    register uint64_t r8 asm("r8") = argument4;
    register uint64_t r9 asm("r9") = argument5;
    register uint64_t rax asm("rax") = number;
    register uint64_t rdi asm("rdi") = argument0;
    register uint64_t rsi asm("rsi") = argument1;
    register uint64_t rdx asm("rdx") = argument2;
    asm volatile("int $0x80" : "+a"(rax)
        : "D"(rdi), "S"(rsi), "d"(rdx), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    return (int64_t)rax;
}

void *memcpy(void *destination, const void *source, size_t size)
{
    uint8_t *out = destination;
    const uint8_t *in = source;
    for (size_t i = 0; i < size; i++) out[i] = in[i];
    return destination;
}

int memcmp(const void *left, const void *right, size_t size)
{
    const uint8_t *a = left;
    const uint8_t *b = right;
    for (size_t i = 0; i < size; i++)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}

void *memmove(void *destination, const void *source, size_t size)
{
    uint8_t *out = destination;
    const uint8_t *in = source;
    if (out < in) {
        for (size_t i = 0; i < size; i++) out[i] = in[i];
    } else if (out > in) {
        for (size_t i = size; i > 0; i--) out[i - 1] = in[i - 1];
    }
    return destination;
}

void *memset(void *destination, int value, size_t size)
{
    uint8_t *out = destination;
    for (size_t i = 0; i < size; i++) out[i] = (uint8_t)value;
    return destination;
}
