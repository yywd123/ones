#ifndef HOST_SHIM_H
#define HOST_SHIM_H
#include <stdint.h>
#include <stddef.h>

#define ZERO_PAGE_SIZE 4096u
#define CAP_RIGHT_MEMORY_MAP (1ull << 8)
#define CAP_RIGHT_CLOSE (1ull << 5)
#define MEMORY_PROT_READ 1u
#define MEMORY_PROT_WRITE 2u
#define SYSCALL_MEMORY_UNMAP 0x7f000802ull
#define SYSCALL_CAP_CLOSE 0x7f000500ull

int64_t zero_syscall6(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5);
int64_t zero_memory_create(uint64_t size, uint64_t rights, uint64_t flags);
int64_t zero_memory_map(uint64_t memory, uintptr_t address, uint64_t protections);
void process_exit(uint64_t status) __attribute__((noreturn));
#endif
