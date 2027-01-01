#include "igfx_gen9_gtt.h"

#include <stddef.h>

static int page_writable(const igfx_gen9_display_t *display, uint64_t gpa)
{
    volatile uint32_t *word = (volatile uint32_t *)
        (display->fb.base + gpa);
    uint32_t saved = *word;
    uint32_t pattern = 0xa5a50000u ^ (uint32_t)gpa;
    *word = pattern;
    __asm__ volatile("sfence" ::: "memory");
    uint32_t got = *word;
    *word = saved;
    __asm__ volatile("sfence" ::: "memory");
    return got == pattern;
}

int igfx_gen9_gtt_pool_select(const igfx_gen9_display_t *display,
        uint32_t pages, igfx_gen9_gtt_pool_t *pool)
{
    if (!display || !pool || pages == 0u || pages > IGFX_GEN9_GTT_POOL_MAX)
        return -1;
    if (!display->gtt.base || !display->fb.base || display->ram_limit == 0)
        return -2;
    *pool = (igfx_gen9_gtt_pool_t) { 0 };

    uint64_t gtt_entries = display->gtt.length / 8u;
    if (gtt_entries < pages)
        return -3;
    uint64_t used_end = display->surface_b + display->fb_size;
    uint64_t first_page = (used_end + IGFX_GEN9_GTT_PAGE_SIZE - 1u)
        / IGFX_GEN9_GTT_PAGE_SIZE;
    if (first_page >= gtt_entries || gtt_entries - first_page < pages)
        return -4;

    for (uint64_t start = first_page;
            start + pages <= gtt_entries; start++) {
        int ok = 1;
        for (uint32_t i = 0; i < pages; i++) {
            uint64_t page = start + i;
            uint32_t entry = igfx_mmio_read32(&display->gtt,
                (uint32_t)(page * 8u));
            uint32_t phys = entry & UINT32_C(0xfffff000);
            if ((entry & 1u) == 0u || phys == 0u
                    || (uint64_t)phys + IGFX_GEN9_GTT_PAGE_SIZE
                        > display->ram_limit) {
                ok = 0;
                break;
            }
            uint64_t gpa = page * IGFX_GEN9_GTT_PAGE_SIZE;
            if (gpa + IGFX_GEN9_GTT_PAGE_SIZE > display->fb.length
                    || !page_writable(display, gpa)) {
                ok = 0;
                break;
            }
        }
        if (!ok)
            continue;
        pool->count = pages;
        pool->first_page = (uint32_t)start;
        pool->gpa = start * IGFX_GEN9_GTT_PAGE_SIZE;
        for (uint32_t i = 0; i < pages; i++) {
            uint32_t entry = igfx_mmio_read32(&display->gtt,
                (uint32_t)((start + i) * 8u));
            pool->phys[i] = entry & UINT32_C(0xfffff000);
        }
        return 0;
    }
    return -5;
}

void igfx_gen9_gtt_pool_release(const igfx_gen9_display_t *display,
        const igfx_gen9_gtt_pool_t *pool)
{
    /* 只读复用已有表项，没有需要撤销的写入。 */
    (void)display;
    (void)pool;
}
