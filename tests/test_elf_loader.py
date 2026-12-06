"""host 跑 ELF 校验：装不装得下，由这些判据决定。

loader 在 ones 这一侧（内核只守 W^X），所以这一层要能被 host 单测钉住：
每造一个坏镜像，都必须被 elf_plan 拒掉；正例只留给合法的 RX 单段。
"""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ZERO = Path(os.environ.get("ZERO_ROOT", Path.home() / "Code" / "zero"))

HARNESS = r'''
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "elf_loader.h"

static uint8_t image[16 * 1024];

/* 这里只测纯解析：syscall 不会走到，给个桩避免链接 guest 运行时。 */
int64_t zero_syscall6(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)number; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return -1;
}

static void w16(size_t o, uint16_t v) { image[o] = v & 0xff; image[o + 1] = v >> 8; }
static void w32(size_t o, uint32_t v) { for (int i = 0; i < 4; i++) image[o + i] = (v >> (8 * i)) & 0xff; }
static void w64(size_t o, uint64_t v) { for (int i = 0; i < 8; i++) image[o + i] = (v >> (8 * i)) & 0xff; }

static void build(uint64_t entry, uint32_t flags, uint64_t vaddr,
                  uint64_t filesz, uint64_t memsz, uint64_t align)
{
    memset(image, 0, sizeof(image));
    image[0] = 0x7f; image[1] = 'E'; image[2] = 'L'; image[3] = 'F';
    image[4] = 2; image[5] = 1; image[6] = 1;
    w16(16, 2); w16(18, 62); w32(20, 1);
    w64(24, entry); w64(32, 64); w16(52, 64); w16(54, 56); w16(56, 1);
    w32(64, 1); w32(68, flags);
    w64(72, 4096); w64(80, vaddr); w64(96, filesz); w64(104, memsz); w64(112, align);
}

static int failures;

static void expect(int accepted, int wanted, const char *name)
{
    if (accepted != wanted) {
        printf("FAIL %s accepted=%d wanted=%d\n", name, accepted, wanted);
        failures++;
    }
}

static int plan(int *count)
{
    elf_plan_t p;
    int rc = elf_plan(image, sizeof(image), &p);
    if (rc == 0 && count) *count = (int)p.segment_count;
    return rc == 0;
}

int main(void)
{
    int count = 0;
    build(0x401008, 5, 0x401000, 16, 4096, 4096);
    expect(plan(&count), 1, "valid RX");
    if (count != 1) { printf("FAIL segment_count=%d\n", count); failures++; }

    build(0x401008, 7, 0x401000, 16, 4096, 4096);
    expect(plan(NULL), 0, "W+X");
    build(0x401008, 6, 0x401000, 16, 4096, 4096);
    expect(plan(NULL), 0, "entry in RW");
    build(0x402000, 5, 0x401000, 16, 4096, 4096);
    expect(plan(NULL), 0, "entry beyond filesz");
    build(0x401008, 5, 0x401000, 4096, 16, 4096);
    expect(plan(NULL), 0, "filesz>memsz");
    build(0x401008, 5, 0x401000, 16, 4096, 4096);
    w16(18, 3);
    expect(plan(NULL), 0, "bad machine");
    build(0x401008, 5, 0x401000, 16, 4096, 4096);
    w16(16, 3);
    expect(plan(NULL), 0, "et_dyn");
    build(0x401008, 5, 0x401000, 16, 4096, 4096);
    w16(56, ELF_MAX_SEGMENTS + 1);
    expect(plan(NULL), 0, "too many segments");
    build(0x401008, 5, 0x401000, 16, 4096, 4096);
    w16(56, 2);
    w32(64 + 56, 1); w32(64 + 56 + 4, 5);
    w64(64 + 56 + 8, 8192); w64(64 + 56 + 16, 0x401000);
    w64(64 + 56 + 32, 16); w64(64 + 56 + 40, 4096); w64(64 + 56 + 48, 4096);
    expect(plan(NULL), 0, "overlapping segments");

    printf("failures=%d\n", failures);
    return failures != 0;
}
'''

@unittest.skipUnless((ZERO / "include" / "zero" / "abi.h").exists(),
                     "需要 zero 仓的公开 ABI 头；设 ZERO_ROOT 指过去")
class ElfLoaderTests(unittest.TestCase):
    def test_plan_rejections(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            harness = work_path / "elf_harness.c"
            harness.write_text(HARNESS)
            binary = work_path / "elf_harness"
            compile_result = subprocess.run(
                ["cc", "-std=c23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "runtime/src"), "-I", str(ZERO / "include"),
                 str(harness), str(ROOT / "runtime/src/elf_loader.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("failures=0", run.stdout)


if __name__ == "__main__":
    unittest.main()
