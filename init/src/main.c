/* 首个启动证人：读取真实公开时钟；错误出口与正常线程退出可区分。 */
#include <zero/experimental/clock.h>
#include <zero/experimental/execution.h>

static long invoke(uint64_t number, uint64_t argument) {
    asm volatile("int $0x80" : "+a"(number) : "D"(argument),
                 "S"(UINT64_C(0)), "d"(UINT64_C(0)) : "rcx", "r11", "memory");
    return (long)number;
}

__attribute__((noreturn)) void ones_init(void) {
    long first = invoke(SYSCALL_CLOCK_MONOTONIC, 0);
    long second = invoke(SYSCALL_CLOCK_MONOTONIC, 0);
    if (first < 0 || second < first) {
        invoke(SYSCALL_PROCESS_EXIT, 1);
        __builtin_trap();
    }
    invoke(SYSCALL_THREAD_EXIT, 0);
    __builtin_trap();
}
