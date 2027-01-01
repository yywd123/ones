#include "igfx_gen9_display.h"

#include <stddef.h>
#include <zero/abi.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/device_lease.h>
#include <zero/experimental/device_lease_syscall.h>
#include <zero/runtime.h>

#define IGFX_GEN9_DISPLAY_BAR0_LENGTH UINT64_C(0x400000)
#define IGFX_GEN9_DISPLAY_GTT_OFFSET UINT64_C(0x800000)
#define IGFX_GEN9_DISPLAY_GTT_LENGTH UINT64_C(0x10000)
#define IGFX_GEN9_DISPLAY_BAR2_LENGTH UINT64_C(0x4000000)
#define IGFX_GEN9_DISPLAY_MMIO_VA UINT64_C(0x54000000)
#define IGFX_GEN9_DISPLAY_GTT_VA UINT64_C(0x55000000)
#define IGFX_GEN9_DISPLAY_FB_VA UINT64_C(0x58000000)
#define IGFX_GEN9_DISPLAY_PROT \
    (ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ \
        | ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_WRITE)
#define IGFX_GEN9_DISPLAY_PLANE_CTL 0x70180u
#define IGFX_GEN9_DISPLAY_PLANE_STRIDE 0x70188u
#define IGFX_GEN9_DISPLAY_PLANE_SURF 0x7019cu
#define IGFX_GEN9_DISPLAY_PLANE_SURFLIVE 0x701acu
#define IGFX_GEN9_DISPLAY_PLANE_SIZE 0x70190u
#define IGFX_GEN9_DISPLAY_PIPE_FRMCOUNT 0x70040u
#define IGFX_GEN9_DISPLAY_PIPE_FLIPCOUNT 0x70044u
#define IGFX_GEN9_DISPLAY_SURFLIVE_ADDR_MASK UINT32_C(0xfffff000)

static int gtt_range_contiguous(const igfx_gen9_display_t *display,
        uint64_t start_page, uint64_t pages)
{
    uint32_t previous = 0;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t offset = (start_page + i) * 8u;
        if (offset + 8u > display->gtt.length)
            return -1;
        uint32_t entry = igfx_mmio_read32(&display->gtt, (uint32_t)offset);
        if ((entry & 1u) == 0u || (entry & UINT32_C(0xfffff000)) == 0u)
            return -1;
        if (i && (entry & UINT32_C(0xfffff000))
                != (previous & UINT32_C(0xfffff000)) + 0x1000u)
            return -1;
        previous = entry;
    }
    return 0;
}

int igfx_gen9_display_open(const igfx_gen9_pci_device_t *gpu, igfx_gen9_display_t *out)
{
    if (!gpu || !out)
        return -1;
    *out = (igfx_gen9_display_t) { 0 };
    out->mmio.grant = -1;
    out->mmio.space = -1;
    out->gtt.grant = -1;
    out->fb.grant = -1;
    out->lease = -1;

    uint64_t bdf = ZERO_EXPERIMENTAL_DEVICE_LEASE_BDF(0, gpu->bus,
        gpu->device, gpu->function);
    out->lease = zero_experimental_device_lease_open(bdf);
    if (out->lease < 0)
        return -10;
    if (zero_experimental_device_lease_allow((uint64_t)out->lease) != 0) {
        (void)zero_experimental_device_lease_revoke((uint64_t)out->lease);
        out->lease = -1;
        return -11;
    }
    if (zero_experimental_device_lease_arm((uint64_t)out->lease) != 0) {
        (void)zero_experimental_device_lease_revoke((uint64_t)out->lease);
        out->lease = -1;
        return -12;
    }

    int ret = igfx_mmio_open(gpu->bar0, IGFX_GEN9_DISPLAY_BAR0_LENGTH,
        (uintptr_t)IGFX_GEN9_DISPLAY_MMIO_VA, IGFX_GEN9_DISPLAY_PROT, &out->mmio);
    if (ret != 0)
        return -2;
    ret = igfx_mmio_map(out->mmio.space,
        gpu->bar0 + IGFX_GEN9_DISPLAY_GTT_OFFSET, IGFX_GEN9_DISPLAY_GTT_LENGTH,
        (uintptr_t)IGFX_GEN9_DISPLAY_GTT_VA, IGFX_GEN9_DISPLAY_PROT, &out->gtt);
    if (ret != 0)
        return -3;
    ret = igfx_mmio_map(out->mmio.space, gpu->bar2,
        IGFX_GEN9_DISPLAY_BAR2_LENGTH, (uintptr_t)IGFX_GEN9_DISPLAY_FB_VA,
        IGFX_GEN9_DISPLAY_PROT, &out->fb);
    if (ret != 0)
        return -4;
    if (gpu->tolud == 0)
        return -9;
    out->ram_limit = gpu->tolud;

    uint32_t plane_ctl = igfx_mmio_read32(&out->mmio,
        IGFX_GEN9_DISPLAY_PLANE_CTL);
    uint32_t plane_size = igfx_mmio_read32(&out->mmio,
        IGFX_GEN9_DISPLAY_PLANE_SIZE);
    uint32_t plane_stride = igfx_mmio_read32(&out->mmio,
        IGFX_GEN9_DISPLAY_PLANE_STRIDE) & 0xffffu;
    out->width = (plane_size & 0xffffu) + 1u;
    out->height = ((plane_size >> 16) & 0xffffu) + 1u;
    out->stride = plane_stride;
    out->pitch = plane_stride * 64u;
    out->tiled = (plane_ctl >> 10u) & 7u;
    out->plane_ctl = plane_ctl;
    if (out->tiled != 0u || out->width < 64u || out->width > 8192u
            || out->height < 64u || out->height > 8192u
            || out->pitch < out->width * 4u)
        return -5;
    out->fb_size = (uint64_t)out->pitch * out->height;
    if (out->fb_size == 0
            || out->fb_size > out->fb.length)
        return -6;
    out->surface_a = 0;
    out->surface_b = (out->fb_size + UINT64_C(0xfff))
        & ~UINT64_C(0xfff);
    if (out->surface_b > out->fb.length
            || out->fb_size > out->fb.length - out->surface_b)
        return -7;

    uint64_t pages = (out->fb_size + UINT64_C(0xfff)) >> 12;
    if (pages == 0 || gtt_range_contiguous(out, 0, pages) != 0
            || gtt_range_contiguous(out, out->surface_b >> 12, pages) != 0)
        return -8;
    out->phys_a0 = igfx_mmio_read32(&out->gtt, 0)
        & UINT32_C(0xfffff000);
    out->phys_b0 = igfx_mmio_read32(&out->gtt,
        (uint32_t)((out->surface_b >> 12) * 8u))
        & UINT32_C(0xfffff000);
    return 0;
}

void igfx_gen9_display_close(igfx_gen9_display_t *display)
{
    if (!display)
        return;
    if (display->lease >= 0)
        (void)zero_experimental_device_lease_revoke((uint64_t)display->lease);
    if (display->fb.grant >= 0)
        (void)zero_cap_close((uint64_t)display->fb.grant);
    if (display->gtt.grant >= 0)
        (void)zero_cap_close((uint64_t)display->gtt.grant);
    if (display->mmio.grant >= 0)
        (void)zero_cap_close((uint64_t)display->mmio.grant);
    if (display->mmio.space >= 0)
        (void)zero_cap_close((uint64_t)display->mmio.space);
    *display = (igfx_gen9_display_t) { 0 };
}

void igfx_gen9_display_fill(igfx_gen9_display_t *display, uint64_t surface,
        uint32_t color)
{
    igfx_gen9_display_fill_rect(display, surface, 0u, 0u,
        display->width, display->height, color);
}

void igfx_gen9_display_fill_rect(igfx_gen9_display_t *display, uint64_t surface,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        uint32_t color)
{
    if (x >= display->width || y >= display->height)
        return;
    if (width > display->width - x)
        width = display->width - x;
    if (height > display->height - y)
        height = display->height - y;
    volatile uint32_t *base =
        (volatile uint32_t *)(display->fb.base + surface)
        + (uint64_t)y * (display->pitch / 4u) + x;
    uint32_t row_words = display->pitch / 4u;
    for (uint32_t row = 0; row < height; row++) {
        volatile uint32_t *line = base + (uint64_t)row * row_words;
        for (uint32_t column = 0; column < width; column++)
            line[column] = color;
    }
}

void igfx_gen9_display_program_plane(igfx_gen9_display_t *display, uint64_t surface)
{
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_CTL,
        display->plane_ctl & ~UINT32_C(0x80000000));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_STRIDE,
        display->stride);
    igfx_mmio_write32(&display->mmio, 0x7018cu, 0u); /* PLANE_POS */
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_SIZE,
        ((display->height - 1u) << 16) | (display->width - 1u));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_SURF,
        (uint32_t)surface);
    igfx_mmio_write32(&display->mmio, 0x6001cu, /* PIPE_SRC_A */
        ((display->width - 1u) << 16) | (display->height - 1u));
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_CTL,
        display->plane_ctl);
}

void igfx_gen9_display_flip(igfx_gen9_display_t *display, uint64_t surface)
{
    igfx_mmio_write32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_SURF,
        (uint32_t)surface);
}

uint32_t igfx_gen9_display_surflive(const igfx_gen9_display_t *display)
{
    return igfx_mmio_read32(&display->mmio, IGFX_GEN9_DISPLAY_PLANE_SURFLIVE);
}

uint32_t igfx_gen9_display_vblank_count(const igfx_gen9_display_t *display)
{
    if (!display)
        return 0u;
    return igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_DISPLAY_PIPE_FRMCOUNT) & 0xffffu;
}

int igfx_gen9_display_flip_async(igfx_gen9_display_t *display,
        uint64_t surface, uint32_t sequence,
        igfx_gen9_flip_request_t *request)
{
    if (!display || !request || request->active)
        return -1;
    request->surface = surface;
    request->sequence = sequence;
    request->start_frame_count = igfx_gen9_display_vblank_count(display);
    request->start_flip_count = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_DISPLAY_PIPE_FLIPCOUNT);
    request->active = 1u;
    igfx_gen9_display_flip(display, surface);
    return 0;
}

int igfx_gen9_display_flip_poll(const igfx_gen9_display_t *display,
        const igfx_gen9_flip_request_t *request,
        igfx_gen9_flip_event_t *event)
{
    if (!display || !request || !event || !request->active)
        return -1;
    uint32_t live = igfx_gen9_display_surflive(display);
    uint32_t frame = igfx_gen9_display_vblank_count(display);
    uint32_t flip = igfx_mmio_read32(&display->mmio,
        IGFX_GEN9_DISPLAY_PIPE_FLIPCOUNT);
    uint32_t target = (uint32_t)request->surface;
    int live_match = (live & IGFX_GEN9_DISPLAY_SURFLIVE_ADDR_MASK)
        == (target & IGFX_GEN9_DISPLAY_SURFLIVE_ADDR_MASK);
    int advanced = frame != request->start_frame_count
        || flip != request->start_flip_count;
    if (!live_match || !advanced)
        return 0;
    *event = (igfx_gen9_flip_event_t) {
        .surface = request->surface,
        .sequence = request->sequence,
        .frame_count = frame,
        .flip_count = flip,
        .frame_delta = (frame - request->start_frame_count) & 0xffffu,
        .flip_delta = flip - request->start_flip_count,
        .surflive = live,
    };
    return 1;
}

int igfx_gen9_display_flip_wait(const igfx_gen9_display_t *display,
        const igfx_gen9_flip_request_t *request, uint32_t spins,
        igfx_gen9_flip_event_t *event)
{
    if (!display || !request || !event || !request->active || spins == 0u)
        return -1;
    for (uint32_t i = 0; i < spins; i++) {
        int ret = igfx_gen9_display_flip_poll(display, request, event);
        if (ret != 0)
            return ret > 0 ? 0 : ret;
    }
    return -2;
}

int igfx_gen9_display_vblank_wait(const igfx_gen9_display_t *display,
        uint32_t start_count, uint32_t spins, uint32_t *out_count)
{
    if (!display || !out_count || spins == 0u)
        return -1;
    for (uint32_t i = 0; i < spins; i++) {
        uint32_t current = igfx_gen9_display_vblank_count(display);
        if (current != (start_count & 0xffffu)) {
            *out_count = current;
            return 0;
        }
    }
    return -2;
}
