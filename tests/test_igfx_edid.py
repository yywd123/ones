"""host 跑 EDID 解析：DTD、standard timing、established timing、CTA SVD
以及 range limits/preferred 选择。

不替代 guest GMBUS 读取；这里钉住字段解码、查表、去重、极性映射、
range limits 过滤和校验失败。
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "igfx_gen9_edid.h"
#include <stdio.h>
#include <string.h>

static void fix_checksum(uint8_t *block)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127; i++)
        sum = (uint8_t)(sum + block[i]);
    block[127] = (uint8_t)(0u - sum);
}

int main(void)
{
    static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    static const uint8_t dtd1080[18] = {
        0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
        0x45, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e };
    static const uint8_t dtd720[18] = {
        0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e, 0x28,
        0x55, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e };

    uint8_t raw[256] = {0};
    memcpy(raw, header, sizeof(header));
    raw[0x08] = 0x05; raw[0x09] = 0xe3;
    raw[0x0a] = 0x02; raw[0x0b] = 0x24;
    raw[0x15] = 53; raw[0x16] = 30;
    raw[0x7e] = 1;
    /* Established: 640x480@60 (DMT 0x04), 1024x768@60 (DMT 0x10). */
    raw[0x23] = 0x20;
    raw[0x24] = 0x08;
    raw[0x25] = 0x00;
    /* Standard: 1080p60 (dup), 1280x1024@60, 1280x960@60,
     * 1280x720@60 (dup), then two unused entries. */
    raw[0x26] = 0xd1; raw[0x27] = 0xc0;
    raw[0x28] = 0x81; raw[0x29] = 0x80;
    raw[0x2a] = 0x81; raw[0x2b] = 0x40;
    raw[0x2c] = 0x81; raw[0x2d] = 0xc0;
    raw[0x2e] = 0x01; raw[0x2f] = 0x01;
    memcpy(raw + 0x36, dtd1080, sizeof(dtd1080));
    /* Range limits descriptor in the second base slot: 0-100Hz,
     * 0-200kHz, 110MHz max pixel clock. */
    static const uint8_t range_desc[18] = {
        0x00, 0x00, 0x00, 0xfd, 0x00, 0, 100, 0, 200, 11,
        0, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(raw + 0x48, range_desc, sizeof(range_desc));
    fix_checksum(raw);

    uint8_t *cea = raw + 128;
    cea[0] = 0x02; cea[1] = 0x03; cea[2] = 0x1e;
    /* Video Data Block: VIC 4 (dup), 16 (dup), 31 (1080p50), 1 (dup). */
    cea[4] = 0x44;
    cea[5] = 4; cea[6] = 16; cea[7] = 31; cea[8] = 1;
    memcpy(cea + 0x1e, dtd720, sizeof(dtd720));
    fix_checksum(cea);

    igfx_gen9_edid_info_t info;
    int ret = igfx_gen9_edid_parse(raw, sizeof(raw), &info);
    if (ret != 0 || info.timing_count != 8 || info.block_count != 2) {
        printf("FAIL parse ret=%d timings=%u blocks=%u\n",
               ret, info.timing_count, info.block_count);
        return 1;
    }
    if (!info.has_preferred || info.preferred_index != 0
            || !info.has_range_limits || info.min_vrate_hz != 0
            || info.max_vrate_hz != 100 || info.min_hrate_khz != 0
            || info.max_hrate_khz != 200 || info.max_pixel_clock_khz != 110000) {
        printf("FAIL descriptors preferred=%u/%u range=%u\n",
               info.has_preferred, info.preferred_index,
               info.has_range_limits);
        return 1;
    }
    igfx_gen9_timing_t t;
    if (igfx_gen9_edid_find_timing(&info, 1280, 720, &t) != 0
            || t.pixel_clock_khz != 74250u || t.hdisplay != 1280u
            || t.vdisplay != 720u || t.hblank != 370u || t.hsync_start != 110u
            || t.hsync_width != 40u || t.vblank != 30u || t.vsync_start != 5u
            || t.vsync_width != 5u || t.hsync_polarity != 0u
            || t.vsync_polarity != 0u) {
        printf("FAIL 720p timing\n");
        return 1;
    }
    if (igfx_gen9_edid_find_timing(&info, 1024, 768, &t) != 0
            || t.pixel_clock_khz != 65000u) {
        printf("FAIL 1024x768 std/established timing\n");
        return 1;
    }
    if (igfx_gen9_edid_find_timing(&info, 1280, 1024, &t) != 0
            || t.pixel_clock_khz != 108000u) {
        printf("FAIL standard timing lookup\n");
        return 1;
    }
    if (igfx_gen9_edid_find_timing(&info, 480, 640, &t) == 0) {
        printf("FAIL absent mode matched\n");
        return 1;
    }
    /* Range limit 110MHz excludes preferred 1080p60 and both 1080p DTD/VIC
     * modes; fallback picks the largest allowed mode (1280x1024@60). */
    if (igfx_gen9_edid_select_preferred(&info, &t) != 0
            || t.hdisplay != 1280u || t.vdisplay != 1024u
            || t.pixel_clock_khz != 108000u) {
        printf("FAIL preferred fallback under range limit\n");
        return 1;
    }
    int saw_1080p50 = 0;
    for (uint32_t i = 0; i < info.timing_count; i++) {
        const igfx_gen9_timing_t *m = &info.timings[i];
        if (m->hdisplay == 1920u && m->vdisplay == 1080u
                && m->hblank == 720u && m->vblank == 45u
                && m->pixel_clock_khz == 148500u)
            saw_1080p50 = 1;
    }
    if (!saw_1080p50) {
        printf("FAIL CTA VIC timing missing\n");
        return 1;
    }
    if (igfx_gen9_edid_find_timing(&info, 1920, 1080, &t) == 0) {
        printf("FAIL range-limited 1080p selected\n");
        return 1;
    }
    raw[127] ^= 1;
    if (igfx_gen9_edid_parse(raw, sizeof(raw), &info) != -3) {
        printf("FAIL bad checksum accepted\n");
        return 1;
    }
    printf("failures=0\n");
    return 0;
}
'''


class EdidTests(unittest.TestCase):
    def test_parse_and_select(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            harness = work_path / "edid_harness.c"
            harness.write_text(HARNESS)
            binary = work_path / "edid_harness"
            compile_result = subprocess.run(
                ["cc", "-std=c23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "drivers/igfx/src"),
                 "-I", str(ROOT / "drivers/igfx/src/gen9"),
                 str(harness),
                 str(ROOT / "drivers/igfx/src/gen9/igfx_gen9_edid.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("failures=0", run.stdout)


if __name__ == "__main__":
    unittest.main()
