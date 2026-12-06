/* bundle 尾部的成员目录：ones 自己解释，内核只负责把 bundle 映射进来。
 *
 * 内核不知道这里有什么（也不该知道）。格式归生产者（tools/build.py）：
 *   trailer（最后 32 字节）："ZONETAIL" + tail_offset + tail_size + count + crc32
 *   tail：16 字节头 + count 个 32 字节项（name[16] / u64 offset / u64 size）+ 数据
 * 所有 offset 都相对 tail 起点，末 32 字节不属于 tail 本身（crc 也不算它）。
 */
#ifndef ONES_BUNDLE_MEMBER_H
#define ONES_BUNDLE_MEMBER_H

#include <stdint.h>

#define ONES_BUNDLE_TRAILER_BYTES 32u
#define ONES_BUNDLE_NAME_BYTES 16u

typedef struct ones_bundle_member {
    const uint8_t *bytes;
    uint64_t size;
} ones_bundle_member_t;

/* 在 bundle 尾部找成员；没有这项、CRC 不对、区间越界都返回负值。 */
int ones_bundle_find(uint64_t bundle_address, uint64_t bundle_bytes,
                     const char *name, ones_bundle_member_t *out);

#endif
