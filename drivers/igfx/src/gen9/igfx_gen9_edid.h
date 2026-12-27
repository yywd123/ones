#pragma once

#include <stdint.h>

#include "igfx_mmio.h"
#include "igfx_gen9_modeset.h"

#define IGFX_GEN9_EDID_BLOCK_SIZE 128u
#define IGFX_GEN9_EDID_MAX_BLOCKS 2u
#define IGFX_GEN9_EDID_MAX_TIMINGS 48u

typedef struct igfx_gen9_edid_info {
    uint16_t manufacturer;
    uint16_t product_code;
    uint8_t width_cm;
    uint8_t height_cm;
    uint8_t block_count;
    uint8_t has_preferred;
    uint8_t preferred_index;
    uint8_t has_range_limits;
    uint16_t min_vrate_hz;
    uint16_t max_vrate_hz;
    uint16_t min_hrate_khz;
    uint16_t max_hrate_khz;
    uint32_t max_pixel_clock_khz;
    uint32_t timing_count;
    igfx_gen9_timing_t timings[IGFX_GEN9_EDID_MAX_TIMINGS];
} igfx_gen9_edid_info_t;

/* 通过 GMBUS 读取 EDID 基础块及首个扩展块（若存在）。pin 是 VBT 的 DDC pin。 */
int igfx_gen9_edid_read(const igfx_mmio_t *mmio, uint8_t pin,
        uint8_t *raw, uint32_t capacity, uint32_t *out_length);

/* 校验 EDID 块并解析基础块/CTA 扩展块中的 DTD、标准时序、established
 * timing、CTA SVD 以及 monitor range limits。重复的模式只保留一份。 */
int igfx_gen9_edid_parse(const uint8_t *raw, uint32_t length,
        igfx_gen9_edid_info_t *out);

/* 按 active 宽度/高度选一个 timing；同一分辨率有多个刷新率时，
 * preferred timing 优先，否则选最接近 60Hz 且满足 range limits 的项。
 * hdisplay/vdisplay 为 0 时等同于 select_preferred。 */
int igfx_gen9_edid_find_timing(const igfx_gen9_edid_info_t *info,
        uint32_t hdisplay, uint32_t vdisplay,
        igfx_gen9_timing_t *out);

/* 选显示器的 preferred timing；若 preferred 超出 range limits 则退回
 * 最大的满足限制的模式。没有可用模式返回负值。 */
int igfx_gen9_edid_select_preferred(const igfx_gen9_edid_info_t *info,
        igfx_gen9_timing_t *out);
