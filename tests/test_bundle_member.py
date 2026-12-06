"""bundle 尾部成员目录：谁能通过、谁必须被拒。

这一层是 ones 自己的格式（内核只把 bundle 映射进来），所以坏布局只能靠自己的
判据挡住：magic、CRC、count、越界的 offset/size 各造一例。
"""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ZERO = Path(os.environ.get("ZERO_ROOT", Path.home() / "Code" / "zero"))

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zero/experimental/construction.h>

#include "bundle_member.h"

static uint8_t bundle[8192];
static uint8_t tail[1024];

static int failures;

static void expect(int accepted, int wanted, const char *name)
{
    if (accepted != wanted) {
        printf("FAIL %s accepted=%d wanted=%d\n", name, accepted, wanted);
        failures++;
    }
}

static void w16(uint8_t *p, size_t o, uint16_t v) { p[o] = v & 0xff; p[o + 1] = v >> 8; }
static void w32(uint8_t *p, size_t o, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[o + i] = (v >> (8 * i)) & 0xff;
}
static void w64(uint8_t *p, size_t o, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[o + i] = (v >> (8 * i)) & 0xff;
}

/* tail = 头(16) + 两项(32*2) + 数据 + trailer(32)，和生产者 tools/build.py 一致。 */
static size_t build_tail(uint16_t header_count, uint16_t trailer_count,
                         uint64_t bad_offset, uint32_t crc_override,
                         int use_override)
{
    memset(tail, 0, sizeof tail);
    memcpy(tail, "ZONETAL0", 8);
    w16(tail, 8, 1);
    w16(tail, 10, header_count);
    size_t payload = 16 + 32 * 2;
    memcpy(tail + 16, "child", 5);
    w64(tail, 16 + 16, bad_offset ? bad_offset : payload);
    w64(tail, 16 + 24, 4);
    memcpy(tail + 16 + 32, "other", 5);
    w64(tail, 16 + 32 + 16, payload + 4);
    w64(tail, 16 + 32 + 24, 4);
    memcpy(tail + payload, "AAAA", 4);
    memcpy(tail + payload + 4, "BBBB", 4);
    size_t size = payload + 8;
    memcpy(tail + size, "ZONETAIL", 8);
    w64(tail, size + 8, size);
    w32(tail, size + 16, trailer_count);
    uint32_t crc = zero_experimental_construction_crc32_update(0, tail, size);
    w32(tail, size + 20, use_override ? crc_override : crc);
    return size + 32;
}

/* bundle = 前缀杂物 + tail，成员地址相对 bundle 起点。 */
static uint64_t wrap(size_t tail_bytes)
{
    memset(bundle, 0x5a, sizeof bundle);
    size_t start = 128;
    memcpy(bundle + start, tail, tail_bytes);
    return (uint64_t)(uintptr_t)bundle + start;
}

static int find_child(uint64_t start, size_t bytes)
{
    ones_bundle_member_t member;
    int status = ones_bundle_find(start, bytes, "child", &member);
    if (status)
        return status;
    if (member.size != 4 || memcmp(member.bytes, "AAAA", 4))
        return 100;
    return 0;
}

int main(void)
{
    size_t bytes = build_tail(2, 2, 0, 0, 0);
    uint64_t start = wrap(bytes);
    expect(find_child(start, bytes), 0, "valid member");
    {
        ones_bundle_member_t member;
        expect(ones_bundle_find(start, bytes, "absent", &member) != 0, 1, "missing name");
    }

    bytes = build_tail(2, 2, 0, 0, 0);
    start = wrap(bytes);
    memcpy((uint8_t *)(uintptr_t)start + bytes - 32, "ZONETAIX", 8);
    expect(find_child(start, bytes) != 0, 1, "bad trailer magic");

    bytes = build_tail(2, 2, 0, 0, 0);
    start = wrap(bytes);
    ((uint8_t *)(uintptr_t)start)[16 + 32 * 2] ^= 0xff;    /* 改数据，CRC 不变 */
    expect(find_child(start, bytes) != 0, 1, "crc mismatch");

    bytes = build_tail(2, 2, 0x100000, 0, 0);
    start = wrap(bytes);
    expect(find_child(start, bytes) != 0, 1, "member beyond tail");

    bytes = build_tail(2, 3, 0, 0, 0);
    start = wrap(bytes);
    expect(find_child(start, bytes) != 0, 1, "count mismatch");

    bytes = build_tail(2, 2, 0, 0, 0);
    start = wrap(bytes);
    expect(find_child(start, 16) != 0, 1, "bundle smaller than trailer");

    bytes = build_tail(2, 2, 0, 0x12345678, 1);
    start = wrap(bytes);
    expect(find_child(start, bytes) != 0, 1, "forged crc");

    printf("failures=%d\n", failures);
    return failures != 0;
}
'''


@unittest.skipUnless((ZERO / "include" / "zero" / "experimental" / "construction.h").exists(),
                     "需要 zero 仓的公开 ABI 头；设 ZERO_ROOT 指过去")
class BundleMemberTests(unittest.TestCase):
    def test_tail_rejections(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            harness = work_path / "bundle_harness.c"
            harness.write_text(HARNESS)
            binary = work_path / "bundle_harness"
            compile_result = subprocess.run(
                ["cc", "-std=c23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "runtime/src"), "-I", str(ZERO / "include"),
                 str(harness), str(ROOT / "runtime/src/bundle_member.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
