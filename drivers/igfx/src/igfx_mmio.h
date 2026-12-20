#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct igfx_mmio {
    volatile uint8_t *base;
    uint64_t length;
    long space;
    long grant;
} igfx_mmio_t;

/* 申请一个 root MMIO space；每个 root 进程中每种 kind 只能打开一次。 */
long igfx_mmio_root_open(void);

/* 从已打开的 root MMIO space 映射一段物理 MMIO。 */
int igfx_mmio_map(long space, uint64_t physical, uint64_t length,
        uintptr_t target_va, uint64_t protections, igfx_mmio_t *out);

/* 便捷入口：打开 root MMIO 并映射；调用者不能再二次 root_open。 */
int igfx_mmio_open(uint64_t physical, uint64_t length, uintptr_t target_va,
        uint64_t protections, igfx_mmio_t *out);

static inline uint32_t igfx_mmio_read32(const igfx_mmio_t *mmio, uint32_t offset)
{
    return *(volatile uint32_t *)(mmio->base + offset);
}

static inline void igfx_mmio_write32(const igfx_mmio_t *mmio, uint32_t offset,
        uint32_t value)
{
    *(volatile uint32_t *)(mmio->base + offset) = value;
}
