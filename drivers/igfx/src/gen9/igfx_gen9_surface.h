#pragma once

#include <stdint.h>

#include "igfx_gen9_display.h"

#define IGFX_GEN9_SURFACE_MAX 4u

/* 驱动自有 scanout surface：GTT 图形地址 + tight linear pitch。当前没有
 * device-visible memory ABI，分配池只覆盖 firmware 留下、display_open 已
 * 校验连续性的两块 surface 槽，并只接受物理页低于 TOLUD 的条目；不重写
 * 物理映射。 */
typedef struct igfx_gen9_surface {
    uint64_t gtt_offset;
    uint32_t physical_base;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t stride;
    uint32_t page_start;
    uint32_t page_count;
    uint8_t in_use;
} igfx_gen9_surface_t;

typedef struct igfx_gen9_surface_pool {
    uint32_t start_page;
    uint32_t end_page;
    igfx_gen9_surface_t surfaces[IGFX_GEN9_SURFACE_MAX];
} igfx_gen9_surface_pool_t;

int igfx_gen9_surface_pool_init(const igfx_gen9_display_t *display,
        igfx_gen9_surface_pool_t *pool);
int igfx_gen9_surface_alloc(igfx_gen9_display_t *display,
        igfx_gen9_surface_pool_t *pool, uint32_t width, uint32_t height,
        igfx_gen9_surface_t **out);
void igfx_gen9_surface_release(igfx_gen9_surface_t *surface);
void igfx_gen9_surface_fill(igfx_gen9_display_t *display,
        const igfx_gen9_surface_t *surface, uint32_t color);
