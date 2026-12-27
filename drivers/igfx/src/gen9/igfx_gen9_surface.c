#include "igfx_gen9_surface.h"

#include <stddef.h>

#define IGFX_GEN9_SURFACE_PAGE_SIZE UINT64_C(4096)

static int page_used(const igfx_gen9_surface_pool_t *pool, uint32_t page)
{
    for (uint32_t i = 0; i < IGFX_GEN9_SURFACE_MAX; i++) {
        const igfx_gen9_surface_t *surface = &pool->surfaces[i];
        if (!surface->in_use)
            continue;
        if (page >= surface->page_start
                && page - surface->page_start < surface->page_count)
            return 1;
    }
    return 0;
}

int igfx_gen9_surface_pool_init(const igfx_gen9_display_t *display,
        igfx_gen9_surface_pool_t *pool)
{
    if (!display || !pool || display->gtt.length < 8u
            || display->ram_limit == 0)
        return -1;
    *pool = (igfx_gen9_surface_pool_t) { 0 };

    /* 只使用 firmware 留下并由 display_open 校验过连续性的两块 surface 槽
     * （0..surface_b+fb_size）；不再继续把未验证的 GTT 表项当作可用 RAM。 */
    uint64_t fb_pages = (display->fb_size + IGFX_GEN9_SURFACE_PAGE_SIZE - 1u)
        / IGFX_GEN9_SURFACE_PAGE_SIZE;
    uint64_t end = (display->surface_b >> 12) + fb_pages;
    uint64_t gtt_pages = display->gtt.length / 8u;
    if (end > gtt_pages)
        end = gtt_pages;
    if (end == 0)
        return -2;
    pool->start_page = 0;
    pool->end_page = (uint32_t)end;
    return 0;
}

int igfx_gen9_surface_alloc(igfx_gen9_display_t *display,
        igfx_gen9_surface_pool_t *pool, uint32_t width, uint32_t height,
        igfx_gen9_surface_t **out)
{
    if (!display || !pool || !out || width < 1u || height < 1u
            || width > 4096u || height > 4096u)
        return -1;
    uint32_t slot = IGFX_GEN9_SURFACE_MAX;
    for (uint32_t i = 0; i < IGFX_GEN9_SURFACE_MAX; i++) {
        if (!pool->surfaces[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == IGFX_GEN9_SURFACE_MAX)
        return -2;

    uint64_t pitch = ((uint64_t)width * 4u + 63u) & ~UINT64_C(63);
    uint64_t bytes = pitch * height;
    uint64_t pages = (bytes + IGFX_GEN9_SURFACE_PAGE_SIZE - 1u)
        / IGFX_GEN9_SURFACE_PAGE_SIZE;
    if (pages == 0u || pages > UINT32_MAX)
        return -3;

    uint32_t run = 0u;
    uint32_t run_phys = 0u;
    uint32_t prev_phys = 0u;
    uint32_t found = 0u;
    for (uint32_t page = pool->start_page; page < pool->end_page; page++) {
        if (page_used(pool, page)) {
            run = 0u;
            continue;
        }
        uint32_t entry = igfx_mmio_read32(&display->gtt, page * 8u);
        uint32_t phys = entry & UINT32_C(0xfffff000);
        uint64_t phys_end = (uint64_t)phys + IGFX_GEN9_SURFACE_PAGE_SIZE;
        if ((entry & 1u) == 0u || phys == 0u
                || phys_end > display->ram_limit) {
            run = 0u;
            continue;
        }
        if (run > 0u && phys == prev_phys + 0x1000u) {
            run++;
        } else {
            run = 1u;
            run_phys = phys;
        }
        prev_phys = phys;
        if (run >= pages) {
            found = page + 1u - (uint32_t)pages;
            break;
        }
    }
    if (run < pages)
        return -4;
    uint64_t gtt_offset = (uint64_t)found * IGFX_GEN9_SURFACE_PAGE_SIZE;
    if (gtt_offset + bytes > display->fb.length)
        return -5;

    igfx_gen9_surface_t *surface = &pool->surfaces[slot];
    *surface = (igfx_gen9_surface_t) {
        .gtt_offset = gtt_offset,
        .physical_base = run_phys,
        .width = width,
        .height = height,
        .pitch = (uint32_t)pitch,
        .stride = (uint32_t)(pitch >> 6),
        .page_start = found,
        .page_count = (uint32_t)pages,
        .in_use = 1u,
    };
    *out = surface;
    return 0;
}

void igfx_gen9_surface_release(igfx_gen9_surface_t *surface)
{
    if (!surface)
        return;
    surface->in_use = 0u;
}

void igfx_gen9_surface_fill(igfx_gen9_display_t *display,
        const igfx_gen9_surface_t *surface, uint32_t color)
{
    if (!display || !surface || !surface->in_use)
        return;
    volatile uint32_t *base = (volatile uint32_t *)
        (display->fb.base + surface->gtt_offset);
    uint32_t row_words = surface->pitch / 4u;
    for (uint32_t row = 0; row < surface->height; row++) {
        volatile uint32_t *line = base + (uint64_t)row * row_words;
        for (uint32_t col = 0; col < surface->width; col++)
            line[col] = color;
    }
}
