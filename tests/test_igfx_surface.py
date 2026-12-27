"""host 跑 igfx Gen9 自有 surface/GTT 分配器：区间、对齐、连续 GTT 校验和释放复用。"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "igfx_gen9_surface.h"
#include <stdio.h>
#include <string.h>

#define GTT_ENTRIES 8192u
static uint32_t gtt[GTT_ENTRIES * 2u];
static uint8_t fbbuf[32u * 1024u * 1024u];

int main(void)
{
    igfx_gen9_display_t display = { 0 };
    display.gtt.base = (volatile uint8_t *)gtt;
    display.gtt.length = sizeof(gtt);
    display.fb.base = fbbuf;
    display.fb.length = sizeof(fbbuf);
    display.fb_size = 0x400000u;
    display.surface_b = 0x400000u;
    display.ram_limit = 0x20000000u + 1500u * 0x1000u;

    for (uint32_t p = 0u; p < 2048u; p++) {
        uint32_t phys = 0x20000000u + p * 0x1000u;
        gtt[p * 2u] = phys | 1u;
        gtt[p * 2u + 1u] = 0u;
    }
    gtt[300u * 2u] = 0u; /* 制造一个洞，分配必须跳过 */

    igfx_gen9_surface_pool_t pool;
    if (igfx_gen9_surface_pool_init(&display, &pool) != 0
            || pool.start_page != 0u || pool.end_page != 2048u) {
        printf("FAIL pool init start=%u end=%u\n",
               pool.start_page, pool.end_page);
        return 1;
    }

    igfx_gen9_surface_t *too_large = NULL;
    if (igfx_gen9_surface_alloc(&display, &pool, 1024u, 1200u,
            &too_large) == 0) {
        printf("FAIL allocation crossed TOLUD\n");
        return 1;
    }

    igfx_gen9_surface_t *a = NULL;
    if (igfx_gen9_surface_alloc(&display, &pool, 640u, 480u, &a) != 0
            || a == NULL || a->page_start != 0u || a->page_count != 300u
            || a->gtt_offset != 0u
            || a->pitch != 2560u || a->stride != 40u
            || a->physical_base != 0x20000000u) {
        printf("FAIL surface A alloc\n");
        return 1;
    }

    igfx_gen9_surface_t *b = NULL;
    if (igfx_gen9_surface_alloc(&display, &pool, 640u, 480u, &b) != 0
            || b == NULL || b->page_start != 301u || b->page_count != 300u
            || b->gtt_offset != 301u * 4096u
            || b->physical_base != 0x20000000u + 301u * 0x1000u) {
        printf("FAIL surface B skip hole\n");
        return 1;
    }

    if (igfx_gen9_surface_alloc(&display, &pool, 5000u, 480u, &a) == 0) {
        printf("FAIL oversized width accepted\n");
        return 1;
    }

    igfx_gen9_surface_t *small = NULL;
    if (igfx_gen9_surface_alloc(&display, &pool, 64u, 64u, &small) != 0
            || small == NULL) {
        printf("FAIL small alloc\n");
        return 1;
    }
    igfx_gen9_surface_fill(&display, small, 0x00123456u);
    volatile uint32_t *pixels = (volatile uint32_t *)
        (fbbuf + small->gtt_offset);
    if (pixels[0] != 0x00123456u
            || pixels[63] != 0x00123456u
            || pixels[63u * (small->pitch / 4u) + 63u] != 0x00123456u) {
        printf("FAIL fill pattern\n");
        return 1;
    }

    igfx_gen9_surface_release(a);
    igfx_gen9_surface_t *reused = NULL;
    if (igfx_gen9_surface_alloc(&display, &pool, 64u, 64u, &reused) != 0
            || reused == NULL || reused->page_start != 0u) {
        printf("FAIL release/reuse start=%u\n",
               reused ? reused->page_start : 0u);
        return 1;
    }
    printf("failures=0\n");
    return 0;
}
'''


class SurfaceTests(unittest.TestCase):
    def test_pool_alloc_release(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            harness = work_path / "surface_harness.c"
            harness.write_text(HARNESS)
            binary = work_path / "surface_harness"
            compile_result = subprocess.run(
                ["cc", "-std=c23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "drivers/igfx/src"),
                 "-I", str(ROOT / "drivers/igfx/src/gen9"),
                 str(harness),
                 str(ROOT / "drivers/igfx/src/gen9/igfx_gen9_surface.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("failures=0", run.stdout)


if __name__ == "__main__":
    unittest.main()
