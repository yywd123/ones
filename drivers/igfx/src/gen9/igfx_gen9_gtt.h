#pragma once

#include <stdint.h>

#include "igfx_gen9_display.h"

#define IGFX_GEN9_GTT_PAGE_SIZE UINT64_C(4096)
#define IGFX_GEN9_GTT_POOL_MAX 2048u

/*
 * probe 池：复用 firmware/GOP 已经建好的 GGTT 映射（display 占用之后的有效页）。
 *
 * 真机 stolen 的 GTT 表里存在「valid 但不可写」的空洞（display 顶部 1MiB，
 * doc/progress.md 2026-12-26），所以不能只看 valid 位：对候选页逐页做
 * BAR2 写-读-回改测试，通过才收进池。不写 GTT 表项；CPU 访问走已有 BAR2
 * （偏移 == GGTT 地址）；ring 的物理地址取该页 GTT 表项的 phys。
 */
typedef struct igfx_gen9_gtt_pool {
    uint32_t count;
    uint32_t first_page;
    uint64_t gpa;
    uint32_t phys[IGFX_GEN9_GTT_POOL_MAX];
} igfx_gen9_gtt_pool_t;

int igfx_gen9_gtt_pool_select(const igfx_gen9_display_t *display,
        uint32_t pages, igfx_gen9_gtt_pool_t *pool);
void igfx_gen9_gtt_pool_release(const igfx_gen9_display_t *display,
        const igfx_gen9_gtt_pool_t *pool);
