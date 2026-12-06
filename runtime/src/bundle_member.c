#include <stddef.h>
#include <stdint.h>

#include <zero/experimental/construction.h>

#include "bundle_member.h"

static const char trailer_magic[8] = {'Z', 'O', 'N', 'E', 'T', 'A', 'I', 'L'};
static const char tail_magic[8] = {'Z', 'O', 'N', 'E', 'T', 'A', 'L', '0'};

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

static int name_matches(const uint8_t *entry, const char *name)
{
    /* 只看 name 的字符串本身：越过 NUL 去读 name[i] 是越界，
     * 读到的东西会被当成名字的一部分，于是永远匹配不上。 */
    for (unsigned i = 0; i < ONES_BUNDLE_NAME_BYTES; i++) {
        uint8_t wanted = (uint8_t)name[i];
        if (entry[i] != wanted)
            return 0;
        if (!wanted)
            return 1;
    }
    return 1;
}

int ones_bundle_find(uint64_t bundle_address, uint64_t bundle_bytes,
                     const char *name, ones_bundle_member_t *out)
{
    if (!bundle_address || !name || !out || bundle_bytes <= ONES_BUNDLE_TRAILER_BYTES)
        return -1;
    const uint8_t *bundle = (const uint8_t *)(uintptr_t)bundle_address;
    const uint8_t *trailer = bundle + bundle_bytes - ONES_BUNDLE_TRAILER_BYTES;
    for (unsigned i = 0; i < sizeof trailer_magic; i++)
        if ((char)trailer[i] != trailer_magic[i])
            return -2;
    /* 尾块紧贴在 trailer 之前：位置只由尾巴自己的长度决定，
     * 这样生产者不需要知道 bundle 前面有多长。 */
    uint64_t size = rd64(trailer + 8);
    uint32_t count = rd32(trailer + 16);
    uint32_t crc = rd32(trailer + 20);
    if (size < 16 || size > bundle_bytes - ONES_BUNDLE_TRAILER_BYTES)
        return -3;
    const uint8_t *tail = trailer - size;
    /* 目录自校验：生产者按 tail 自己的字节算 CRC，装载方不信任布局。 */
    uint32_t computed = zero_experimental_construction_crc32_update(0, tail,
                                                                    (size_t)size);
    if (computed != crc)
        return -4;
    for (unsigned i = 0; i < sizeof tail_magic; i++)
        if ((char)tail[i] != tail_magic[i])
            return -5;
    if (rd16(tail + 8) != 1 || rd16(tail + 10) != count)
        return -6;
    if (16 + (uint64_t)count * 32 > size)
        return -7;
    for (uint32_t index = 0; index < count; index++) {
        const uint8_t *entry = tail + 16 + (size_t)index * 32;
        if (!name_matches(entry, name))
            continue;
        uint64_t member_offset = rd64(entry + 16);
        uint64_t member_size = rd64(entry + 24);
        if (!member_size || member_offset > size || member_size > size - member_offset)
            return -8;
        out->bytes = tail + member_offset;
        out->size = member_size;
        return 0;
    }
    return -9;
}
