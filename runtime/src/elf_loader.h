#pragma once

#include <stdint.h>

#define ELF_MAX_SEGMENTS 8u
#define ELF_HEADER_BYTES 64u
#define ELF_PHDR_BYTES 56u
#define ELF_MAX_IMAGE_BYTES (16ull * 1024 * 1024)
#define ELF_MAX_MAPPING_BYTES (64ull * 1024 * 1024)

typedef struct elf_segment {
    uint64_t virtual_address;
    uint64_t file_offset;
    uint64_t file_bytes;
    uint64_t memory_bytes;
    uint32_t protections;
} elf_segment_t;

typedef struct elf_plan {
    uint64_t entry;
    uint32_t segment_count;
    elf_segment_t segments[ELF_MAX_SEGMENTS];
} elf_plan_t;

/* 纯解析/校验：不改状态。成功返回 0。 */
int elf_plan(const uint8_t *image, uint64_t image_bytes, elf_plan_t *out);

/* 把 image 装进 INERT 目标进程，失败返回负的阶跃码（-1..-6）。 */
long elf_load(uint64_t target_process, const uint8_t *image,
              uint64_t image_bytes, uint64_t *entry_out);
