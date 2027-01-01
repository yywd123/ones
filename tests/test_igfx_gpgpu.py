"""host 跑 Gen9 GPGPU probe 的 GTT alias 池、内存结构与命令包字段（不发真人命令）。"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "igfx_gen9_gpgpu.h"
#include "igfx_gen9_gtt.h"
#include <stdio.h>
#include <string.h>

#define GTT_ENTRIES 8192u
static uint32_t gtt[GTT_ENTRIES * 2u];
static uint8_t fbbuf[32u * 1024u * 1024u];
static uint8_t kernel_pat[208u];

static void fill_gtt(uint64_t valid_from, uint64_t valid_to)
{
    memset(gtt, 0, sizeof(gtt));
    for (uint64_t p = valid_from; p < valid_to; p++) {
        uint32_t phys = 0x20000000u + (uint32_t)(p * 0x1000u);
        gtt[p * 2u] = phys | 1u;
        gtt[p * 2u + 1u] = 0u;
    }
}

int main(void)
{
    igfx_gen9_display_t display = { 0 };
    display.gtt.base = (volatile uint8_t *)gtt;
    display.gtt.length = sizeof(gtt);
    display.fb.base = fbbuf;
    display.fb.length = sizeof(fbbuf);
    display.fb_size = 0x100000u;
    display.surface_b = 0x400000u;
    display.ram_limit = 0x20000000u + 4096u * 0x1000u;

    for (uint32_t i = 0; i < sizeof(kernel_pat); i++)
        kernel_pat[i] = (uint8_t)(i * 7u + 3u);

    /* 1) 池选择：display 占用到 page 1280，之后 valid 页（含写测试）可用。 */
    fill_gtt(0u, 8192u);
    igfx_gen9_gtt_pool_t pool;
    if (igfx_gen9_gtt_pool_select(&display, IGFX_GEN9_GPGPU_POOL_PAGES,
            &pool) != 0) {
        printf("FAIL pool select\n");
        return 1;
    }
    if (pool.first_page != 1280u
            || pool.count != IGFX_GEN9_GPGPU_POOL_PAGES
            || pool.gpa != (uint64_t)1280u * 0x1000u
            || pool.phys[0] != 0x20000000u + 1280u * 0x1000u
            || pool.phys[2] != 0x20000000u + 1282u * 0x1000u
            || gtt[1280u * 2u] != ((0x20000000u + 1280u * 0x1000u) | 1u)) {
        printf("FAIL pool shape first=%u gpa=0x%llx phys0=0x%x\n",
            pool.first_page, (unsigned long long)pool.gpa, pool.phys[0]);
        return 1;
    }
    /* 只读复用：池不改 GTT 表项 */
    igfx_gen9_gtt_pool_release(&display, &pool);
    if (gtt[1280u * 2u] != ((0x20000000u + 1280u * 0x1000u) | 1u)) {
        printf("FAIL pool should not modify gtt\n");
        return 1;
    }
    /* display 之后没有 valid 页时拒绝 */
    fill_gtt(0u, 1280u);
    if (igfx_gen9_gtt_pool_select(&display, IGFX_GEN9_GPGPU_POOL_PAGES,
            &pool) == 0) {
        printf("FAIL pool should reject no free pages\n");
        return 1;
    }

    /* 2) 内存结构 */
    fill_gtt(0u, 8192u);
    if (igfx_gen9_gtt_pool_select(&display, IGFX_GEN9_GPGPU_POOL_PAGES,
            &pool) != 0) {
        printf("FAIL pool reselect\n");
        return 1;
    }
    if (igfx_gen9_gpgpu_prepare_memory(&display, &pool, kernel_pat,
            sizeof(kernel_pat)) != 0) {
        printf("FAIL prepare\n");
        return 1;
    }
    volatile uint8_t *mem = fbbuf + pool.gpa;
    volatile uint32_t *m32 = (volatile uint32_t *)mem;
    uint32_t gpa_a = (uint32_t)(pool.gpa + IGFX_GEN9_GPGPU_BUF_A);
    uint32_t gpa_b = (uint32_t)(pool.gpa + IGFX_GEN9_GPGPU_BUF_B);
    if (m32[IGFX_GEN9_GPGPU_RSS_A / 4u] != 0x835d4000u
            || m32[IGFX_GEN9_GPGPU_RSS_A / 4u + 2u] != 0x0001007fu
            || m32[IGFX_GEN9_GPGPU_RSS_A / 4u + 3u] != 3u
            || m32[IGFX_GEN9_GPGPU_RSS_A / 4u + 7u] != 0x09770000u
            || m32[IGFX_GEN9_GPGPU_RSS_A / 4u + 8u] != gpa_a
            || m32[IGFX_GEN9_GPGPU_RSS_B / 4u + 8u] != gpa_b) {
        printf("FAIL RSS\n");
        return 1;
    }
    if (m32[IGFX_GEN9_GPGPU_BT / 4u] != IGFX_GEN9_GPGPU_RSS_A
            || m32[IGFX_GEN9_GPGPU_BT / 4u + 1u] != IGFX_GEN9_GPGPU_RSS_B) {
        printf("FAIL binding table\n");
        return 1;
    }
    if (m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 3u] != 32u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 4u] != 1u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 8u] != gpa_a
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 10u] != gpa_b
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 16u] != 0x00010000u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 23u] != 0x000f000eu
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 24u] != 0x00110010u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 31u] != 0x001f001eu
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 32u] != 0u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 48u] != 0u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 56u] != 0u
            || m32[IGFX_GEN9_GPGPU_PAYLOAD / 4u + 12u] != 32u) {
        printf("FAIL payload\n");
        return 1;
    }
    if (m32[IGFX_GEN9_GPGPU_IDD / 4u] != IGFX_GEN9_GPGPU_KERNEL
            || m32[IGFX_GEN9_GPGPU_IDD / 4u + 2u] != 0x00080000u
            || m32[IGFX_GEN9_GPGPU_IDD / 4u + 4u] != 0x102u
            || m32[IGFX_GEN9_GPGPU_IDD / 4u + 5u] != 0x00060000u
            || m32[IGFX_GEN9_GPGPU_IDD / 4u + 6u] != 1u
            || m32[IGFX_GEN9_GPGPU_IDD / 4u + 7u] != 2u) {
        printf("FAIL IDD\n");
        return 1;
    }
    for (uint32_t i = 0; i < sizeof(kernel_pat); i++) {
        if (mem[IGFX_GEN9_GPGPU_KERNEL + i] != kernel_pat[i]) {
            printf("FAIL kernel copy at %u\n", i);
            return 1;
        }
    }

    /* 3) 命令包字段 */
    uint32_t cmd[160];
    if (igfx_gen9_gpgpu_build_packets(&pool, 0u, cmd, 160u) != 0u
            || igfx_gen9_gpgpu_build_packets(&pool, 4u, cmd, 127u) != 0u) {
        printf("FAIL packet guards\n");
        return 1;
    }
    uint32_t n = igfx_gen9_gpgpu_build_packets(&pool, 4u, cmd, 160u);
    if (n != 130u
            || cmd[0] != 0x69041310u || cmd[1] != 0u
            || cmd[2] != 0u || cmd[3] != 0u || cmd[4] != 0u
            || cmd[5] != 0u || cmd[6] != 0x11000001u
            || cmd[7] != 0x2248u || cmd[8] != 0u
            || cmd[9] != 0x7a000004u || cmd[10] != 0u
            || cmd[15] != 0x7a000004u || cmd[16] != 0x00140cbcu
            || cmd[21] != 0x61010011u
            || cmd[22] != (((uint32_t)pool.gpa & 0xfffff000u) | 1u | 0x40u)
            || cmd[24] != 0x00040000u
            || cmd[25] != (((uint32_t)pool.gpa & 0xfffff000u) | 1u | 0x40u)
            || cmd[33] != 0xfffff001u || cmd[36] != 0xfffff001u
            || cmd[40] != 0x7a000004u || cmd[41] != 0x00101021u
            || cmd[46] != 0x7a000004u || cmd[47] != 0x00000c0cu
            || cmd[52] != 0x780e0000u || cmd[53] != 0u
            || cmd[54] != 0x69041312u
            || cmd[55] != 0x7a000004u || cmd[56] != 0x00100000u
            || cmd[61] != 0x70000007u
            || cmd[64] != ((167u << 16) | 0x280u)
            || cmd[66] != 0x00020008u
            || cmd[70] != 0x70020002u || cmd[71] != 0u
            || cmd[72] != 32u || cmd[73] != 0x400u
            || cmd[74] != 0x7105000du || cmd[76] != 256u
            || cmd[77] != 0x200u || cmd[78] != 0x80000000u
            || cmd[81] != 4u || cmd[84] != 1u || cmd[86] != 1u
            || cmd[87] != 0xffffffffu || cmd[88] != 0xffffffffu
            || cmd[89] != 0x70040000u || cmd[90] != 0u
            || cmd[91] != 0x7a000004u || cmd[92] != 0x00101021u
            || cmd[97] != 0x7a000004u || cmd[98] != 0x01104080u
            || cmd[99] != (((uint32_t)pool.gpa + 0x300u) & ~7u)
            || cmd[101] != 0xC0FFEE01u
            || cmd[103] != 0x7a000004u || cmd[104] != 0x00101021u
            || cmd[109] != 0x7a000004u || cmd[110] != 0x00000c0cu
            || cmd[115] != 0x69041310u
            || cmd[116] != 0x70000007u
            || cmd[119] != ((167u << 16) | 0x200u)
            || cmd[121] != 0x00020000u
            || cmd[125] != 0x13040003u || cmd[129] != 0u) {
        printf("FAIL packet fields n=%u\n", n);
        for (uint32_t i = 0; i < n; i++)
            printf("  cmd[%u]=0x%08x\n", i, cmd[i]);
        return 1;
    }
    printf("gpgpu fields=0\n");
    return 0;
}
'''


class GpgpuTests(unittest.TestCase):
    def test_gtt_and_packets(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            harness = work_path / "gpgpu_harness.c"
            harness.write_text(HARNESS)
            binary = work_path / "gpgpu_harness"
            compile_result = subprocess.run(
                ["cc", "-std=c23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "drivers/igfx/src"),
                 "-I", str(ROOT / "drivers/igfx/src/gen9"),
                 str(harness),
                 str(ROOT / "drivers/igfx/src/gen9/igfx_gen9_gtt.c"),
                 str(ROOT / "drivers/igfx/src/gen9/igfx_gen9_rcs.c"),
                 str(ROOT / "drivers/igfx/src/gen9/igfx_gen9_gpgpu.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("gpgpu fields=0", run.stdout)


if __name__ == "__main__":
    unittest.main()
