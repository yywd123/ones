/* ones 自己的极简 syscall 运行时；不把 Zero 的 runtime 源复制进来。 */
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/execution.h>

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

__attribute__((noreturn)) void process_exit(uint64_t status)
{
    (void)zero_syscall6(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

void *memcpy(void *destination, const void *source, size_t size)
{
    uint8_t *out = destination;
    const uint8_t *in = source;
    for (size_t i = 0; i < size; i++) out[i] = in[i];
    return destination;
}

void *memset(void *destination, int value, size_t size)
{
    uint8_t *out = destination;
    for (size_t i = 0; i < size; i++) out[i] = (uint8_t)value;
    return destination;
}
