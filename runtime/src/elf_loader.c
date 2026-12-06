/*
 * ones 侧 ELF64 loader（M1）。只认 ET_EXEC；不做符号解析、不做重定位、不做签名。
 * 边界见 zero `doc/roadmap/runtime-loading.md`：
 *   解析、建对象、写字节、封写、映射、设入口全在用户态；
 *   内核只保证"任何映射不许 W+X"并提供 create/map/seal 原语。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/memory_object.h>

#include "elf_loader.h"

int64_t zero_syscall6(uint64_t number, uint64_t argument0,
        uint64_t argument1, uint64_t argument2, uint64_t argument3,
        uint64_t argument4, uint64_t argument5);


#define ELF_PT_LOAD 1u
#define ELF_PF_X 1u
#define ELF_PF_W 2u
#define ELF_PF_R 4u

/* loader 自己的临时写入窗口：每段用它映射进自己，写完就撤。 */
#define ELF_STAGING_VA 0x20000000ULL

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
        | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

int elf_plan(const uint8_t *image, uint64_t image_bytes, elf_plan_t *out)
{
    if (!image || !out)
        return -1;
    if (image_bytes < ELF_HEADER_BYTES || image_bytes > ELF_MAX_IMAGE_BYTES)
        return -1;
    if (image[0] != 0x7f || image[1] != 'E' || image[2] != 'L' || image[3] != 'F')
        return -1;
    if (image[4] != 2 || image[5] != 1 || image[6] != 1)
        return -1;
    for (size_t i = 7; i < 16; i++)
        if (image[i])
            return -1;
    /* ET_EXEC only：没有重定位器，就不假装能装 ET_DYN。 */
    if (rd16(image + 16) != 2 || rd16(image + 18) != 62 || rd32(image + 20) != 1
            || rd32(image + 48) != 0)
        return -1;
    uint64_t entry = rd64(image + 24);
    uint64_t phoff = rd64(image + 32);
    uint16_t ehsize = rd16(image + 52);
    uint16_t phentsize = rd16(image + 54);
    uint16_t phnum = rd16(image + 56);
    if (ehsize != ELF_HEADER_BYTES || phentsize != ELF_PHDR_BYTES
            || phnum == 0 || phnum > ELF_MAX_SEGMENTS)
        return -1;
    if (phoff < ELF_HEADER_BYTES || phoff > image_bytes
            || (uint64_t)phnum * ELF_PHDR_BYTES > image_bytes - phoff)
        return -1;

    elf_plan_t plan = {0};
    plan.entry = entry;
    uint64_t mapped = 0;
    bool entry_backed = false;
    for (uint16_t index = 0; index < phnum; index++) {
        const uint8_t *phdr = image + phoff + (size_t)index * ELF_PHDR_BYTES;
        /* 只加载 PT_LOAD；PT_GNU_STACK 之类的描述性项跳过。
         * PT_INTERP / PT_DYNAMIC / PT_TLS 要解释器或重定位器，这里没有。 */
        uint32_t kind = rd32(phdr);
        if (kind != ELF_PT_LOAD) {
            if (kind == 2u || kind == 3u || kind == 7u)
                return -1;
            continue;
        }
        uint32_t flags = rd32(phdr + 4);
        uint64_t offset = rd64(phdr + 8);
        uint64_t vaddr = rd64(phdr + 16);
        uint64_t filesz = rd64(phdr + 32);
        uint64_t memsz = rd64(phdr + 40);
        uint64_t align = rd64(phdr + 48);
        if (!(flags & ELF_PF_R))
            return -1;
        if ((flags & ELF_PF_W) && (flags & ELF_PF_X))
            return -1;
        if (filesz > memsz || (filesz == 0 && memsz == 0))
            return -1;
        if (offset > image_bytes || filesz > image_bytes - offset)
            return -1;
        if (align > 1 && ((align & (align - 1)) || vaddr % align != offset % align))
            return -1;
        if (vaddr % ZERO_PAGE_SIZE)
            return -1;
        if (memsz > image_bytes * 16u)    /* 段比镜像大一个数量级，肯定写错了 */
            return -1;
        /* 段的 memsz/filesz 是字节数，不保证页整数倍：装载按页向上取整，
         * 重叠检测也用取整后的区间，否则 0xfc8 这种尾巴会漏判。 */
        if (memsz == 0)
            return -1;
        uint64_t pages = (memsz + ZERO_PAGE_SIZE - 1) & ~(ZERO_PAGE_SIZE - 1);
        uint64_t end = vaddr + pages;
        if (end < vaddr || end - vaddr > ELF_MAX_MAPPING_BYTES)
            return -1;
        for (uint32_t previous = 0; previous < plan.segment_count; previous++) {
            const elf_segment_t *other = &plan.segments[previous];
            uint64_t other_end = other->virtual_address + other->memory_bytes;
            if (vaddr < other_end && other->virtual_address < end)
                return -1;
        }
        mapped += pages;
        if (mapped > ELF_MAX_MAPPING_BYTES)
            return -1;
        uint32_t prot = MEMORY_PROT_READ;
        if (flags & ELF_PF_W)
            prot |= MEMORY_PROT_WRITE;
        if (flags & ELF_PF_X)
            prot |= MEMORY_PROT_EXEC;
        if ((prot & MEMORY_PROT_EXEC) && entry >= vaddr && entry < vaddr + filesz)
            entry_backed = true;
        elf_segment_t *segment = &plan.segments[plan.segment_count++];
        segment->virtual_address = vaddr;
        segment->file_offset = offset;
        segment->file_bytes = filesz;
        segment->memory_bytes = pages;
        segment->protections = prot;
    }
    if (!entry_backed)
        return -1;
    *out = plan;
    return 0;
}

static long capacity_close(uint64_t capability)
{
    return zero_syscall6(SYSCALL_CAP_CLOSE, capability, 0, 0, 0, 0, 0);
}

long elf_load(uint64_t target_process, const uint8_t *image,
              uint64_t image_bytes, uint64_t *entry_out)
{
    elf_plan_t plan;
    if (elf_plan(image, image_bytes, &plan))
        return -1;
    for (uint32_t index = 0; index < plan.segment_count; index++) {
        const elf_segment_t *segment = &plan.segments[index];
        long object = zero_syscall6(SYSCALL_MEMORY_CREATE, segment->memory_bytes,
                                    CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_MEMORY_SEAL
                                        | CAP_RIGHT_CLOSE,
                                    0, 0, 0, 0);
        if (object < 0)
            return -2;
        /* 先映射进自己 RW 才能写字节；写完撤掉这层临时视图。 */
        if (zero_syscall6(SYSCALL_MEMORY_MAP, (uint64_t)object, ELF_STAGING_VA,
                          MEMORY_PROT_READ | MEMORY_PROT_WRITE, 0, 0, 0) != 0) {
            (void)capacity_close((uint64_t)object);
            return -3;
        }
        volatile uint8_t *destination = (volatile uint8_t *)(uintptr_t)ELF_STAGING_VA;
        for (uint64_t copied = 0; copied < segment->file_bytes; copied++)
            destination[copied] = image[segment->file_offset + copied];
        if (zero_syscall6(SYSCALL_MEMORY_UNMAP, (uint64_t)object, 0, 0, 0, 0, 0)
                != 0) {
            (void)capacity_close((uint64_t)object);
            return -4;
        }
        /* 封存要在映射进目标之前：内核要求 EXEC 映射必须已 EXEC_FINAL。 */
        uint64_t seals = 0;
        if (segment->protections & MEMORY_PROT_EXEC)
            seals |= MEMORY_SEAL_EXEC_FINAL;
        if (!(segment->protections & MEMORY_PROT_WRITE))
            seals |= MEMORY_SEAL_NO_WRITE;
        if (seals && zero_syscall6(SYSCALL_MEMORY_SEAL, (uint64_t)object, 0,
                                   segment->memory_bytes, seals, 0, 0) != 0) {
            (void)capacity_close((uint64_t)object);
            return -5;
        }
        if (zero_syscall6(
                ZERO_EXPERIMENTAL_CONSTRUCTION_SYSCALL_MEMORY_MAP_INTO_PROCESS,
                (uint64_t)object, target_process, segment->virtual_address,
                segment->protections, 0, 0) != 0) {
            (void)capacity_close((uint64_t)object);
            return -6;
        }
        (void)capacity_close((uint64_t)object);
    }
    *entry_out = plan.entry;
    return 0;
}
