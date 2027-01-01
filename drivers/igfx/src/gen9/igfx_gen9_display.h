#pragma once

#include <stdint.h>

#include "igfx_mmio.h"
#include "igfx_gen9_pci.h"

/* 原生 iGPU 当前接管 firmware 已配置的 plane A；surface 以 GTT 图形地址表示。
 * 这里只管理 linear scanout surface，modeset/PLL/DDI 仍由 firmware 初始化。 */
typedef struct igfx_gen9_display {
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
    /* GTT 条目指向的物理页必须低于 host bridge TOLUD；其上可能进入 MMIO
     * 空洞（GTT 表仍可能带 valid 位，但读写不产生 RAM 行为）。 */
    uint64_t ram_limit;
    int64_t lease;
} igfx_gen9_display_t;

int igfx_gen9_display_open(const igfx_gen9_pci_device_t *gpu, igfx_gen9_display_t *out);
void igfx_gen9_display_close(igfx_gen9_display_t *display);
void igfx_gen9_display_fill(igfx_gen9_display_t *display, uint64_t surface, uint32_t color);
void igfx_gen9_display_fill_rect(igfx_gen9_display_t *display, uint64_t surface,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        uint32_t color);
void igfx_gen9_display_program_plane(igfx_gen9_display_t *display, uint64_t surface);
void igfx_gen9_display_flip(igfx_gen9_display_t *display, uint64_t surface);
uint32_t igfx_gen9_display_surflive(const igfx_gen9_display_t *display);

/* 串口/MMIO 轮询式 flip 完成事件：记录计划 surface、起始帧/flip 计数；
 * poll 在 SURFLIVE 指向目标且 frame/flip 计数前进后返回 1；wait 轮询到完成。 */
typedef struct igfx_gen9_flip_request {
    uint64_t surface;
    uint32_t sequence;
    uint32_t start_frame_count;
    uint32_t start_flip_count;
    uint8_t active;
} igfx_gen9_flip_request_t;

typedef struct igfx_gen9_flip_event {
    uint64_t surface;
    uint32_t sequence;
    uint32_t frame_count;
    uint32_t flip_count;
    uint32_t frame_delta;
    uint32_t flip_delta;
    uint32_t surflive;
} igfx_gen9_flip_event_t;

uint32_t igfx_gen9_display_vblank_count(const igfx_gen9_display_t *display);
int igfx_gen9_display_flip_async(igfx_gen9_display_t *display,
        uint64_t surface, uint32_t sequence,
        igfx_gen9_flip_request_t *request);
int igfx_gen9_display_flip_poll(const igfx_gen9_display_t *display,
        const igfx_gen9_flip_request_t *request,
        igfx_gen9_flip_event_t *event);
int igfx_gen9_display_flip_wait(const igfx_gen9_display_t *display,
        const igfx_gen9_flip_request_t *request, uint32_t spins,
        igfx_gen9_flip_event_t *event);
int igfx_gen9_display_vblank_wait(const igfx_gen9_display_t *display,
        uint32_t start_count, uint32_t spins, uint32_t *out_count);
