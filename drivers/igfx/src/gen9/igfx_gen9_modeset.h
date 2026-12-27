#pragma once

#include <stdint.h>

#include "igfx_gen9_display.h"

/* Gen9 pipe A 的当前时序/端口只读状态；pixel_clock_khz 在没有
 * EDID/DPLL 反算时按 60Hz 估算，仅用于 replay 校验。 */
typedef struct igfx_gen9_timing {
    uint32_t pixel_clock_khz;
    uint32_t hdisplay;
    uint32_t hblank;
    uint32_t hsync_start;
    uint32_t hsync_width;
    uint32_t vdisplay;
    uint32_t vblank;
    uint32_t vsync_start;
    uint32_t vsync_width;
    uint8_t interlace;
    uint8_t hsync_polarity; /* 0=positive/unknown, 2=negative/inverted */
    uint8_t vsync_polarity;
} igfx_gen9_timing_t;

typedef struct igfx_gen9_pipe_state {
    igfx_gen9_timing_t timing;
    uint8_t port; /* TRANS_CONF DDI select (1..4) */
    uint8_t mode; /* TRANS_CONF mode field */
} igfx_gen9_pipe_state_t;

/* 读取当前 pipe A 的时序寄存器与 TRANS_CONF 选择；只读，不写硬件。 */
int igfx_gen9_modeset_read(const igfx_gen9_display_t *display,
        igfx_gen9_pipe_state_t *out);

/* 写 timings/极性到 pipe A；不接管 PLL/DDI enable，留给后续 modeset 序列。 */
int igfx_gen9_modeset_write_timing(const igfx_gen9_display_t *display,
        const igfx_gen9_timing_t *timing);

/* 用 firmware 当前的时序/端口做一次同模式 replay：关 plane、重写 timing、
 * 重写 PIPE_MISC/MSA/TRANS_CONF、使能电源井和 DDI、再恢复 plane。
 * 不改 PLL，用于真机上先验证寄存器接管路径。 */
int igfx_gen9_modeset_replay(igfx_gen9_display_t *display);

/* 从 pixel_clock_khz 计算 DPLL CFGCR1/CFGCR2 的低位字段，保留旧寄存器中
 * CFGCR1[31:24]/CFGCR2[31:16] 的内容。只计算、不写寄存器；返回 0 表示
 * 找到满足容差的 P/base 组合。 */
int igfx_gen9_modeset_pll_calc(uint32_t pixel_clock_khz,
        uint32_t old_cfgcr1, uint32_t old_cfgcr2,
        uint32_t *cfgcr1, uint32_t *cfgcr2);

/* 只允许同值重写：按 pixel_clock_khz 计算并确认与当前 CFGCR1/2 一致后，
 * 把相同值写回 DPLL1，等待 DPLL1 lock 并回读校验。用于先验证 PLL 写路径。 */
int igfx_gen9_modeset_pll_rewrite_same(igfx_gen9_display_t *display,
        uint32_t pixel_clock_khz, uint32_t *status_out);

/* 切换到指定 timing/surface：计算并写入 DPLL CFGCR，等待 lock，重写
 * timing/pipe/trans/DDI 和 plane 几何。surface 必须落在 display 的 FB 内。 */
int igfx_gen9_modeset_apply_mode(igfx_gen9_display_t *display,
        const igfx_gen9_timing_t *timing, uint32_t width, uint32_t height,
        uint64_t surface);
