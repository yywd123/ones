#pragma once

#include <stdint.h>

#include "igfx_mmio.h"
#include "igfx_pci.h"

/* 原生 iGPU 当前接管 firmware 已配置的 plane A；surface 以 GTT 图形地址表示。
 * 这里只管理 linear scanout surface，modeset/PLL/DDI 仍由 firmware 初始化。 */
typedef struct igfx_display {
    igfx_mmio_t mmio;
    igfx_mmio_t gtt;
    igfx_mmio_t fb;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pitch;
    uint32_t tiled;
    uint32_t plane_ctl;
    uint64_t fb_size;
    uint64_t surface_a;
    uint64_t surface_b;
    uint32_t phys_a0;
    uint32_t phys_b0;
} igfx_display_t;

int igfx_display_open(const igfx_pci_device_t *gpu, igfx_display_t *out);
void igfx_display_close(igfx_display_t *display);
void igfx_display_fill(igfx_display_t *display, uint64_t surface, uint32_t color);
void igfx_display_fill_rect(igfx_display_t *display, uint64_t surface,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        uint32_t color);
void igfx_display_program_plane(igfx_display_t *display, uint64_t surface);
void igfx_display_flip(igfx_display_t *display, uint64_t surface);
uint32_t igfx_display_surflive(const igfx_display_t *display);
