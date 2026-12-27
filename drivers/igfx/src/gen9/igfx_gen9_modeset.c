#include "igfx_gen9_modeset.h"

#include <stddef.h>

#define IGFX_GEN9_MMIO_HTOTAL_A 0x60000u
#define IGFX_GEN9_MMIO_HBLANK_A 0x60004u
#define IGFX_GEN9_MMIO_HSYNC_A 0x60008u
#define IGFX_GEN9_MMIO_VTOTAL_A 0x6000cu
#define IGFX_GEN9_MMIO_VBLANK_A 0x60010u
#define IGFX_GEN9_MMIO_VSYNC_A 0x60014u
#define IGFX_GEN9_MMIO_VSYNCSHIFT_A 0x60028u
#define IGFX_GEN9_MMIO_PIPECONF_A 0x70008u
#define IGFX_GEN9_MMIO_TRANS_CONF_A 0x60400u
#define IGFX_GEN9_MMIO_TRANS_MSA_MISC_A 0x60410u
#define IGFX_GEN9_MMIO_PIPE_MISC_A 0x70030u
#define IGFX_GEN9_MMIO_PWR_WELL_CTL1 0x45400u
#define IGFX_GEN9_MMIO_DDI_BUF_CTL 0x64000u
#define IGFX_GEN9_MMIO_PLANE_CTL_A 0x70180u
#define IGFX_GEN9_MMIO_PLANE_SURF_A 0x7019cu

#define IGFX_GEN9_PIPECONF_INTERLACE (1u << 21)
#define IGFX_GEN9_TRANS_CONF_HSYNC_POLARITY (1u << 16)
#define IGFX_GEN9_TRANS_CONF_VSYNC_POLARITY (1u << 17)

static uint32_t pack_start_end(uint32_t start, uint32_t end)
{
    return (start - 1u) | ((end - 1u) << 16);
}

int igfx_gen9_modeset_read(const igfx_gen9_display_t *display,
        igfx_gen9_pipe_state_t *out)
{
    if (!display || !out)
        return -1;

    uint32_t htotal = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_HTOTAL_A);
    uint32_t hsync = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_HSYNC_A);
    uint32_t vtotal = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_VTOTAL_A);
    uint32_t vsync = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_VSYNC_A);
    uint32_t pipeconf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPECONF_A);
    uint32_t trans_conf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_CONF_A);

    igfx_gen9_timing_t timing = { 0 };
    timing.hdisplay = (htotal & 0xffffu) + 1u;
    uint32_t htotal_end = (htotal >> 16) + 1u;
    if (htotal_end < timing.hdisplay)
        return -2;
    timing.hblank = htotal_end - timing.hdisplay;

    uint32_t hsync_start = (hsync & 0xffffu) + 1u;
    uint32_t hsync_end = (hsync >> 16) + 1u;
    if (hsync_start < timing.hdisplay || hsync_end < hsync_start)
        return -3;
    timing.hsync_start = hsync_start - timing.hdisplay;
    timing.hsync_width = hsync_end - hsync_start;

    timing.vdisplay = (vtotal & 0xffffu) + 1u;
    uint32_t vtotal_end = (vtotal >> 16) + 1u;
    if (vtotal_end < timing.vdisplay)
        return -4;
    timing.vblank = vtotal_end - timing.vdisplay;

    uint32_t vsync_start = (vsync & 0xffffu) + 1u;
    uint32_t vsync_end = (vsync >> 16) + 1u;
    if (vsync_start < timing.vdisplay || vsync_end < vsync_start)
        return -5;
    timing.vsync_start = vsync_start - timing.vdisplay;
    timing.vsync_width = vsync_end - vsync_start;

    timing.interlace = (pipeconf & IGFX_GEN9_PIPECONF_INTERLACE) ? 1u : 0u;
    timing.hsync_polarity = (trans_conf & IGFX_GEN9_TRANS_CONF_HSYNC_POLARITY)
        ? 2u : 0u;
    timing.vsync_polarity = (trans_conf & IGFX_GEN9_TRANS_CONF_VSYNC_POLARITY)
        ? 2u : 0u;

    /* 没有 EDID/DPLL 反算时按 60Hz 估算，只作为 replay 的目标频率。 */
    uint64_t htotal_total = (uint64_t)timing.hdisplay + timing.hblank;
    uint64_t vtotal_total = (uint64_t)timing.vdisplay + timing.vblank;
    timing.pixel_clock_khz = (uint32_t)((htotal_total * vtotal_total * 60u)
        / 1000u);
    if (timing.pixel_clock_khz == 0u)
        return -6;

    out->timing = timing;
    out->port = (uint8_t)((trans_conf >> 28) & 7u);
    out->mode = (uint8_t)((trans_conf >> 24) & 7u);
    return 0;
}

int igfx_gen9_modeset_write_timing(const igfx_gen9_display_t *display,
        const igfx_gen9_timing_t *timing)
{
    if (!display || !timing || timing->hdisplay < 2u
            || timing->vdisplay < 2u || timing->hblank == 0u
            || timing->vblank == 0u)
        return -1;

    uint32_t htotal = timing->hdisplay + timing->hblank;
    uint32_t vtotal = timing->vdisplay + timing->vblank;
    if (htotal <= timing->hdisplay || vtotal <= timing->vdisplay)
        return -2;
    if (timing->hsync_start + timing->hsync_width
            > htotal - timing->hdisplay)
        return -3;
    if (timing->vsync_start + timing->vsync_width
            > vtotal - timing->vdisplay)
        return -4;

    uint32_t hsync_start_abs = timing->hdisplay - 1u
        + timing->hsync_start;
    uint32_t vsync_start_abs = timing->vdisplay - 1u
        + timing->vsync_start;

    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_HTOTAL_A,
        pack_start_end(timing->hdisplay, htotal));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_HBLANK_A,
        pack_start_end(timing->hdisplay, htotal));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_HSYNC_A,
        pack_start_end(hsync_start_abs + 1u,
            hsync_start_abs + timing->hsync_width + 1u));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_VTOTAL_A,
        pack_start_end(timing->vdisplay, vtotal));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_VBLANK_A,
        pack_start_end(timing->vdisplay, vtotal));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_VSYNC_A,
        pack_start_end(vsync_start_abs + 1u,
            vsync_start_abs + timing->vsync_width + 1u));

    if (timing->interlace) {
        igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_VSYNCSHIFT_A,
            hsync_start_abs - ((timing->hdisplay - 1u
                + timing->hblank) >> 1));
    }

    uint32_t pipeconf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPECONF_A);
    if (timing->interlace)
        pipeconf |= IGFX_GEN9_PIPECONF_INTERLACE;
    else
        pipeconf &= ~IGFX_GEN9_PIPECONF_INTERLACE;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PIPECONF_A, pipeconf);

    uint32_t trans_conf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_CONF_A);
    trans_conf &= ~(IGFX_GEN9_TRANS_CONF_HSYNC_POLARITY
        | IGFX_GEN9_TRANS_CONF_VSYNC_POLARITY);
    if (timing->hsync_polarity == 2u)
        trans_conf |= IGFX_GEN9_TRANS_CONF_HSYNC_POLARITY;
    if (timing->vsync_polarity == 2u)
        trans_conf |= IGFX_GEN9_TRANS_CONF_VSYNC_POLARITY;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_TRANS_CONF_A,
        trans_conf);
    return 0;
}

static int ddi_power_enable(igfx_gen9_display_t *display, uint8_t port)
{
    uint32_t enable = 0, state = 0;
    switch (port) {
    case 1:
        enable = 0x20u;
        state = 0x10u;
        break;
    case 2:
        enable = 0x80u;
        state = 0x40u;
        break;
    case 3:
        enable = 0x200u;
        state = 0x100u;
        break;
    case 0:
    case 4:
        enable = 0x8u;
        state = 0x4u;
        break;
    default:
        return -1;
    }
    uint32_t value = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PWR_WELL_CTL1);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PWR_WELL_CTL1,
        value | enable);
    for (uint32_t spin = 0; spin < 100000u; spin++) {
        if ((igfx_mmio_read32(&display->mmio,
                IGFX_GEN9_MMIO_PWR_WELL_CTL1) & state) != 0u)
            return 0;
    }
    return -8;
}

static const uint8_t pll_p_list0[] = {
    4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 30,
    32, 36, 40, 42, 44, 48, 52, 54, 56, 60, 64, 66,
    68, 70, 72, 76, 78, 80, 84, 88, 90, 92, 96, 98
};

static const uint8_t pll_p_list1[] = { 3, 5, 7, 9, 15, 21, 35 };

static const uint64_t pll_base_hz[3] = {
    8400000000ull, 9000000000ull, 9600000000ull
};

static int pll_find_ratio(const uint8_t *p_list, uint32_t count,
        uint64_t scaled_clock, uint8_t *base_index, uint8_t *p_out,
        uint64_t *best_error)
{
    int found = 0;
    for (uint32_t base = 0; base < 3u; base++) {
        uint64_t target = pll_base_hz[base];
        for (uint32_t i = 0; i < count; i++) {
            uint64_t candidate = scaled_clock * p_list[i];
            uint64_t error;
            int accepted;
            if (candidate <= target) {
                error = 10000ull * (target - candidate) / target;
                accepted = error < 600ull;
            } else {
                error = 10000ull * (candidate - target) / target;
                accepted = error < 100ull;
            }
            if (accepted && error <= *best_error) {
                found = 1;
                *p_out = p_list[i];
                *base_index = (uint8_t)base;
                *best_error = error;
            }
        }
    }
    return found;
}

static void pll_factor_p(uint32_t p, uint32_t factors[3])
{
    factors[0] = 0;
    factors[1] = 0;
    factors[2] = 0;
    if ((p & 1u) != 0u) {
        if (p == 3u || p == 9u) {
            factors[1] = 1u;
            factors[2] = p / 3u;
        } else {
            if (p == 5u || p == 7u) {
                factors[0] = p;
                factors[1] = 1u;
                factors[2] = 1u;
                return;
            }
            if (p != 15u) {
                if (p == 21u) {
                    factors[0] = 7u;
                    factors[1] = 1u;
                    factors[2] = 3u;
                } else if (p == 35u) {
                    factors[0] = 7u;
                    factors[1] = 1u;
                    factors[2] = 5u;
                }
                return;
            }
            factors[1] = 1u;
            factors[2] = 5u;
        }
        factors[0] = 3u;
        return;
    }
    uint32_t half = p >> 1;
    if (half == 1u || half == 2u || half == 3u || half == 5u) {
        factors[0] = 2u;
        factors[1] = 1u;
        factors[2] = half;
        return;
    }
    if ((p & 2u) != 0u) {
        if (half % 3u == 0u) {
            factors[0] = 3u;
            factors[1] = half / 3u;
        } else {
            if (half % 7u != 0u)
                return;
            factors[0] = 7u;
            factors[1] = half / 7u;
        }
        factors[2] = 2u;
    } else {
        factors[0] = 2u;
        factors[2] = 2u;
        factors[1] = p >> 2;
    }
}

int igfx_gen9_modeset_pll_calc(uint32_t pixel_clock_khz,
        uint32_t old_cfgcr1, uint32_t old_cfgcr2,
        uint32_t *cfgcr1, uint32_t *cfgcr2)
{
    if (!cfgcr1 || !cfgcr2 || pixel_clock_khz == 0u)
        return -1;
    uint64_t scaled_clock = 5000ull * pixel_clock_khz;
    uint8_t base_index = 0;
    uint8_t p = 0;
    uint64_t best_error = 600ull;
    int found = pll_find_ratio(pll_p_list0,
        (uint32_t)(sizeof(pll_p_list0) / sizeof(pll_p_list0[0])),
        scaled_clock, &base_index, &p, &best_error);
    if (!found) {
        found = pll_find_ratio(pll_p_list1,
            (uint32_t)(sizeof(pll_p_list1) / sizeof(pll_p_list1[0])),
            scaled_clock, &base_index, &p, &best_error);
    }
    if (!found)
        return -1;

    uint64_t vco = scaled_clock * p;
    uint64_t div_int = vco / 24000000ull;
    uint64_t rem = vco % 24000000ull;
    uint64_t frac = (rem << 15) / 24000000ull;
    uint32_t frac_field = ((uint32_t)frac | 0xFFC00000u) << 9;
    uint32_t c1 = (uint32_t)div_int | frac_field
        | (old_cfgcr1 & 0xFF000000u);

    uint32_t factors[3];
    pll_factor_p(p, factors);
    uint32_t p_field = 0;
    if (factors[1] > 1u)
        p_field = (factors[1] << 8) | 0x80u;
    uint32_t n3 = 0;
    switch (factors[2]) {
    case 1u:
        n3 = 3u;
        break;
    case 2u:
        n3 = 1u;
        break;
    case 3u:
        n3 = 2u;
        break;
    default:
        break;
    }
    uint32_t n_field = (32u * n3) | p_field;
    uint32_t n2 = 0;
    switch (factors[0]) {
    case 2u:
        n2 = 1u;
        break;
    case 3u:
        n2 = 2u;
        break;
    case 7u:
        n2 = 4u;
        break;
    default:
        break;
    }
    uint32_t cfg2_fields = (4u * n2) | n_field;
    uint32_t base_field = 0;
    if (base_index == 0u)
        base_field = 3u;
    else if (base_index == 1u)
        base_field = 1u;
    uint32_t c2 = base_field | cfg2_fields | (old_cfgcr2 & 0xFFFF0000u);
    *cfgcr1 = c1;
    *cfgcr2 = c2;
    return 0;
}

#define IGFX_GEN9_MMIO_DPLL1_CFGCR1 0x6c040u
#define IGFX_GEN9_MMIO_DPLL1_CFGCR2 0x6c044u
#define IGFX_GEN9_MMIO_DPLL_STATUS 0x6c060u
#define IGFX_GEN9_MMIO_DPLL_DDI_B 0x46014u
#define IGFX_GEN9_MMIO_PLANE_WM_A 0x70240u
#define IGFX_GEN9_MMIO_WM_LINETIME_A 0x45270u
#define IGFX_GEN9_DPLL1_LOCK (1u << 8)

/* 行时间水线：linetime = ceil(htotal * 8000 / pixel_clock)，
 * 写入 PIPE_WM_LINETIME[8:0]。 */
static uint32_t modeset_wm_linetime(const igfx_gen9_timing_t *timing)
{
    uint64_t htotal = (uint64_t)timing->hdisplay + timing->hblank;
    uint64_t clock = timing->pixel_clock_khz;
    if (clock == 0)
        return 0;
    if (timing->interlace)
        clock *= 2u;
    uint64_t value = (htotal * 8000u + clock - 1u) / clock;
    if (value > 0x1ffu)
        value = 0x1ffu;
    return (uint32_t)value;
}

/* PLANE_WM 计算；wm_scale 是管线延迟系数（默认 2，可由当前 PLANE_WM
 * 反推）。 */
static uint32_t modeset_plane_wm(const igfx_gen9_timing_t *timing,
        uint32_t width, uint32_t bpp_bytes, uint32_t wm_scale)
{
    if (timing->pixel_clock_khz == 0 || bpp_bytes == 0 || wm_scale == 0)
        return 0;
    uint64_t htotal = (uint64_t)timing->hdisplay + timing->hblank;
    uint64_t clock = timing->pixel_clock_khz;
    if (timing->interlace)
        clock *= 2u;
    uint64_t stride = ((uint64_t)width * bpp_bytes + 63u) & ~UINT64_C(63);
    uint64_t term1 = ((uint64_t)bpp_bytes * clock * wm_scale) / 1000u;
    uint64_t lines = (clock * wm_scale + htotal * 1000u - 1u)
        / (htotal * 1000u);
    uint64_t term2 = lines * stride;
    uint64_t budget = term1 < term2 ? term1 : term2;
    uint64_t low = ((budget + 0x1ffu) >> 9) + 1u;
    uint64_t high = (budget + stride - 1u) / stride;
    return UINT32_C(0x80000000) | (((uint32_t)(high & 0x1ffffu)) << 14)
        | ((uint32_t)low & 0x3fffu);
}

int igfx_gen9_modeset_pll_rewrite_same(igfx_gen9_display_t *display,
        uint32_t pixel_clock_khz, uint32_t *status_out)
{
    if (!display)
        return -1;
    uint32_t old1 = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL1_CFGCR1);
    uint32_t old2 = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL1_CFGCR2);
    uint32_t cfgcr1 = 0, cfgcr2 = 0;
    int ret = igfx_gen9_modeset_pll_calc(pixel_clock_khz,
        old1, old2, &cfgcr1, &cfgcr2);
    if (ret != 0)
        return -2;
    if (cfgcr1 != old1 || cfgcr2 != old2)
        return -3;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_DPLL1_CFGCR1, cfgcr1);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_DPLL1_CFGCR2, cfgcr2);
    uint32_t status = 0;
    int locked = 0;
    for (uint32_t spin = 0; spin < 1000000u; spin++) {
        status = igfx_mmio_read32(&display->mmio,
            IGFX_GEN9_MMIO_DPLL_STATUS);
        if ((status & IGFX_GEN9_DPLL1_LOCK) != 0u) {
            locked = 1;
            break;
        }
    }
    uint32_t read1 = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL1_CFGCR1);
    uint32_t read2 = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL1_CFGCR2);
    if (status_out)
        *status_out = status;
    if (!locked)
        return -4;
    if (read1 != cfgcr1 || read2 != cfgcr2)
        return -5;
    return 0;
}

int igfx_gen9_modeset_apply_mode(igfx_gen9_display_t *display,
        const igfx_gen9_timing_t *timing, uint32_t width, uint32_t height,
        uint64_t surface)
{
    if (!display || !timing || width < 64u || height < 64u
            || width > 4096u || height > 4096u)
        return -1;
    if ((uint64_t)height * display->pitch > display->fb_size)
        return -2;
    uint64_t new_stride_bytes = ((uint64_t)width * 4u + 63u)
        & ~UINT64_C(63);
    if (new_stride_bytes > display->pitch)
        return -9;
    if (surface + (uint64_t)height * new_stride_bytes > display->fb.length)
        return -3;
    uint32_t trans_conf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_CONF_A);
    uint8_t port = (uint8_t)((trans_conf >> 28) & 7u);
    if (port < 1u || port > 4u)
        return -4;

    uint32_t old1 = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL1_CFGCR1);
    uint32_t old2 = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL1_CFGCR2);
    uint32_t cfgcr1 = 0, cfgcr2 = 0;
    int ret = igfx_gen9_modeset_pll_calc(timing->pixel_clock_khz,
        old1, old2, &cfgcr1, &cfgcr2);
    if (ret != 0)
        return -5;

    /* 从当前 PLANE_WM 反推管线延迟系数（默认 2）。 */
    uint32_t wm_scale = 2u;
    uint32_t old_wm = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PLANE_WM_A);
    igfx_gen9_pipe_state_t old_state;
    if (old_wm != 0u
            && igfx_gen9_modeset_read(display, &old_state) == 0) {
        for (uint32_t cand = 1u; cand <= 64u; cand++) {
            if (modeset_plane_wm(&old_state.timing, display->width, 4u,
                    cand) == old_wm) {
                wm_scale = cand;
                break;
            }
        }
    }

    uint32_t plane_ctl = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PLANE_CTL_A);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PLANE_CTL_A,
        plane_ctl & ~0x80000000u);
    uint32_t pipeconf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPECONF_A);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PIPECONF_A,
        pipeconf & ~0x80000000u);
    trans_conf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_CONF_A);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_TRANS_CONF_A,
        trans_conf & ~0x80000000u);
    for (volatile uint32_t spin = 0; spin < 2000000u; spin++) {
    }

    /* DPLLCFG selector 2 对应 DPLL_DDI_B。先清 bit31，写 CFGCR，再置 bit31；
     * 写完后等待约 3ms 再查 lock。 */
    uint32_t dpll_ddi = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DPLL_DDI_B);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_DPLL_DDI_B,
        dpll_ddi & ~0x80000000u);
    for (volatile uint32_t spin = 0; spin < 500000u; spin++) {
    }
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_DPLL1_CFGCR1, cfgcr1);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_DPLL1_CFGCR2, cfgcr2);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_DPLL_DDI_B,
        dpll_ddi | 0x80000000u);
    for (volatile uint32_t spin = 0; spin < 2000000u; spin++) {
    }
    int locked = 0;
    for (uint32_t spin = 0; spin < 1000000u; spin++) {
        if ((igfx_mmio_read32(&display->mmio, IGFX_GEN9_MMIO_DPLL_STATUS)
                & IGFX_GEN9_DPLL1_LOCK) != 0u) {
            locked = 1;
            break;
        }
    }
    if (!locked)
        return -6;

    ret = igfx_gen9_modeset_write_timing(display, timing);
    if (ret != 0)
        return -7;

    uint32_t wm_lt = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_WM_LINETIME_A);
    wm_lt &= ~0x1ffu;
    wm_lt |= modeset_wm_linetime(timing);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_WM_LINETIME_A, wm_lt);
    uint32_t new_wm = modeset_plane_wm(timing, width, 4u, wm_scale);
    if (new_wm != 0u)
        igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PLANE_WM_A,
            new_wm);

    uint32_t pipe_misc = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPE_MISC_A);
    pipe_misc &= ~(0x7u << 5);
    pipe_misc |= (1u << 5);
    pipe_misc &= ~(0x3u << 2);
    pipe_misc &= ~(1u << 4);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PIPE_MISC_A, pipe_misc);
    uint32_t msa = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_MSA_MISC_A);
    msa &= ~(0x7u << 5);
    msa |= (1u << 5);
    msa |= 1u;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_TRANS_MSA_MISC_A, msa);

    /* 在 trans_conf enable 前对 CHICKEN_TRANS 的 bits18:17 做一次
     * 置位/清零。 */
    uint32_t chicken_addr = 0x420c0u;
    if (port == 2u)
        chicken_addr = 0x420c4u;
    else if (port == 3u)
        chicken_addr = 0x420c8u;
    else if (port == 4u)
        chicken_addr = 0x420d8u;
    uint32_t chicken = igfx_mmio_read32(&display->mmio, chicken_addr);
    igfx_mmio_write32(&display->mmio, chicken_addr, chicken | 0x000c0000u);
    for (volatile uint32_t spin = 0; spin < 500000u; spin++) {
    }
    igfx_mmio_write32(&display->mmio, chicken_addr, chicken & ~0x000c0000u);

    trans_conf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_CONF_A);
    trans_conf &= ~(0x7u << 28);
    trans_conf |= ((uint32_t)port & 7u) << 28;
    trans_conf &= ~(0x7u << 20);
    trans_conf |= 0x80000000u;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_TRANS_CONF_A,
        trans_conf);
    pipeconf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPECONF_A);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PIPECONF_A,
        pipeconf | 0x80000000u);
    ret = ddi_power_enable(display, port);
    if (ret != 0)
        return -8;
    uint32_t ddi = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DDI_BUF_CTL + (uint32_t)port * 0x100u);
    igfx_mmio_write32(&display->mmio,
        IGFX_GEN9_MMIO_DDI_BUF_CTL + (uint32_t)port * 0x100u,
        ddi | 0x80000000u);

    igfx_mmio_write32(&display->mmio, 0x70188u /* PLANE_STRIDE */,
        (uint32_t)(new_stride_bytes >> 6));
    igfx_mmio_write32(&display->mmio, 0x7018cu /* PLANE_POS */, 0u);
    igfx_mmio_write32(&display->mmio, 0x70190u /* PLANE_SIZE */,
        ((height - 1u) << 16) | (width - 1u));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PLANE_SURF_A,
        (uint32_t)surface);
    igfx_mmio_write32(&display->mmio, 0x6001cu,
        ((width - 1u) << 16) | (height - 1u));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PLANE_CTL_A,
        plane_ctl);
    return 0;
}

int igfx_gen9_modeset_replay(igfx_gen9_display_t *display)
{
    if (!display)
        return -1;
    igfx_gen9_pipe_state_t state;
    int ret = igfx_gen9_modeset_read(display, &state);
    if (ret != 0)
        return ret;
    if (state.port < 1u || state.port > 4u)
        return -9;

    uint32_t surf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PLANE_SURF_A);
    uint32_t plane_ctl = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PLANE_CTL_A);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PLANE_CTL_A,
        plane_ctl & ~0x80000000u);
    (void)igfx_mmio_read32(&display->mmio, IGFX_GEN9_MMIO_PLANE_SURF_A);

    ret = igfx_gen9_modeset_write_timing(display, &state.timing);
    if (ret != 0)
        return ret;

    /* 24bpp (XRGB8888)：PIPE_MISC 的 bpc 字段=1，bit2/3/4 清；MSA 的
     * color depth=1，bit0=1；TRANS_CONF 的 bpc 字段=0。 */
    uint32_t pipe_misc = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPE_MISC_A);
    pipe_misc &= ~(0x7u << 5);
    pipe_misc |= (1u << 5);
    pipe_misc &= ~(0x3u << 2);
    pipe_misc &= ~(1u << 4);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PIPE_MISC_A, pipe_misc);

    uint32_t msa = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_MSA_MISC_A);
    msa &= ~(0x7u << 5);
    msa |= (1u << 5);
    msa |= 1u;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_TRANS_MSA_MISC_A, msa);

    uint32_t trans_conf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_TRANS_CONF_A);
    trans_conf &= ~(0x7u << 28);
    trans_conf |= ((uint32_t)state.port & 7u) << 28;
    trans_conf &= ~(0x7u << 20);
    trans_conf |= 0x80000000u;
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_TRANS_CONF_A,
        trans_conf);

    uint32_t pipeconf = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_PIPECONF_A);
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_MMIO_PIPECONF_A,
        pipeconf | 0x80000000u);

    ret = ddi_power_enable(display, state.port);
    if (ret != 0)
        return ret;
    uint32_t ddi = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_MMIO_DDI_BUF_CTL + (uint32_t)state.port * 0x100u);
    igfx_mmio_write32(&display->mmio,
        IGFX_GEN9_MMIO_DDI_BUF_CTL + (uint32_t)state.port * 0x100u,
        ddi | 0x80000000u);

    igfx_gen9_display_program_plane(display, surf);
    return 0;
}
