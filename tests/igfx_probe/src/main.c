/* ones 原生 Intel iGPU probe：PCI 配置、OpRegion、VBT 和 firmware plane A 接管。
 *
 * 当前不依赖固件 framebuffer：通过 BAR0 读显示寄存器、通过 BAR2/GTT 写显存，
 * 验证双 surface flip、自写 GTT 表项、EDID 模式选择以及 modeset/PLL/DDI 接管。 */
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/x86_64.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/device_lease.h>
#include <zero/experimental/device_lease_syscall.h>
#include <zero/runtime.h>

#include "igfx_gen9_display.h"
#include "igfx_gen9_edid.h"
#include "igfx_gen9_modeset.h"
#include "igfx_gen9_surface.h"
#ifdef IGFX_PROBE_GPGPU
#include "igfx_gen9_gpgpu.h"
#include "igfx_add1_kernel.h"
#include "igfx_saxpy2_kernel.h"
#include "igfx_saxpy2_v4_kernel.h"
#include "igfx_saxpy2_v4x8_kernel.h"
#include "igfx_saxpy2_gs8_kernel.h"
#include "igfx_saxpy2_mt_kernel.h"
#include "igfx_slm_test_kernel.h"
#include "igfx_sgemm_naive2_kernel.h"
#include "igfx_sgemm_tile4x4_kernel.h"
#include "igfx_sgemm_slm_kernel.h"
#include "igfx_int8_dot_w_kernel.h"
#include "igfx_int8_dot_u4_kernel.h"
#endif
#include "igfx_mmio.h"
#include "igfx_gen9_opregion.h"
#include "igfx_gen9_pci.h"
#include "igfx_gen9_vbt.h"
#include "serial.h"
#include <zero/experimental/resource_grant_syscall.h>
#include <zero/experimental/x86_64_syscall.h>

#define ECAM_VA UINT64_C(0x40000000)
#define ECAM_BUSES 4u
#define ECAM_MAP_BYTES (UINT64_C(0x100000) * ECAM_BUSES)
#define COM1_PORT UINT16_C(0x3f8)
#define COM2_PORT UINT16_C(0x2f8)

/* 真机只接了 COM1（0x3f8）；QEMU 验收习惯看 COM2（0x2f8）。同时写两份，
 * 两个口都拿不到才算日志通道失败。 */
static ones_serial_t g_log_com1 = { .grant = -1, .space = -1 };
static ones_serial_t g_log_com2 = { .grant = -1, .space = -1 };

static long pio_write_byte(long grant, uint64_t offset, uint8_t value);
static long pio_read_byte(long grant, uint64_t offset);

static void serial_put(ones_serial_t *port, char value)
{
    if (!port || port->grant < 0)
        return;
    for (uint64_t spin = 0; spin < 1000000u; spin++) {
        long lsr = pio_read_byte(port->grant, 5);
        if (lsr < 0 || (lsr & 0x20))
            break;
    }
    (void)pio_write_byte(port->grant, 0, (uint8_t)value);
}

static void serial_write(const char *bytes, uint64_t length)
{
    for (uint64_t i = 0; i < length; i++) {
        if (bytes[i] == '\n') {
            serial_put(&g_log_com1, '\r');
            serial_put(&g_log_com2, '\r');
        }
        serial_put(&g_log_com1, bytes[i]);
        serial_put(&g_log_com2, bytes[i]);
    }
}

static void log_text(const char *text)
{
    size_t length = 0;
    while (text[length])
        length++;
    serial_write(text, length);
}

static void log_char(char value)
{
    serial_write(&value, 1);
}

static void log_hex(uint64_t value, unsigned digits)
{
    static const char table[] = "0123456789abcdef";
    char out[16];
    if (digits > sizeof(out))
        digits = sizeof(out);
    for (unsigned i = 0; i < digits; i++)
        out[i] = table[(value >> (4u * (digits - 1u - i))) & 0xfu];
    serial_write(out, digits);
}

static void log_dec(uint64_t value)
{
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10u));
        value /= 10u;
    } while (value);
    while (count)
        serial_write(&digits[--count], 1);
}

#ifdef IGFX_PROBE_MODESET_REPLAY
static void dump_replay_regs(const char *tag,
        const igfx_gen9_display_t *display, uint8_t port)
{
    const igfx_mmio_t *m = &display->mmio;
    log_text("probe: replay-regs ");
    log_text(tag);
    log_text(" htotal=0x");
    log_hex(igfx_mmio_read32(m, 0x60000u), 8);
    log_text(" hblank=0x");
    log_hex(igfx_mmio_read32(m, 0x60004u), 8);
    log_text(" hsync=0x");
    log_hex(igfx_mmio_read32(m, 0x60008u), 8);
    log_text(" vtotal=0x");
    log_hex(igfx_mmio_read32(m, 0x6000cu), 8);
    log_text(" vblank=0x");
    log_hex(igfx_mmio_read32(m, 0x60010u), 8);
    log_text(" vsync=0x");
    log_hex(igfx_mmio_read32(m, 0x60014u), 8);
    log_text(" pipe_src=0x");
    log_hex(igfx_mmio_read32(m, 0x6001cu), 8);
    log_text(" trans_conf=0x");
    log_hex(igfx_mmio_read32(m, 0x60400u), 8);
    log_text(" msa=0x");
    log_hex(igfx_mmio_read32(m, 0x60410u), 8);
    log_text(" pipeconf=0x");
    log_hex(igfx_mmio_read32(m, 0x70008u), 8);
    log_text(" pipe_misc=0x");
    log_hex(igfx_mmio_read32(m, 0x70030u), 8);
    log_text(" pwr_well=0x");
    log_hex(igfx_mmio_read32(m, 0x45400u), 8);
    log_text(" ddi_buf=0x");
    log_hex(igfx_mmio_read32(m, 0x64000u + (uint32_t)port * 0x100u), 8);
    log_text(" plane_ctl=0x");
    log_hex(igfx_mmio_read32(m, 0x70180u), 8);
    log_text(" plane_stride=0x");
    log_hex(igfx_mmio_read32(m, 0x70188u), 8);
    log_text(" plane_pos=0x");
    log_hex(igfx_mmio_read32(m, 0x7018cu), 8);
    log_text(" plane_size=0x");
    log_hex(igfx_mmio_read32(m, 0x70190u), 8);
    log_text(" plane_surf=0x");
    log_hex(igfx_mmio_read32(m, 0x7019cu), 8);
    log_text(" live=0x");
    log_hex(igfx_mmio_read32(m, 0x701acu), 8);
    log_char('\n');
}
#endif

static __attribute__((noreturn)) void fail(uint64_t code)
{
    log_text("igfx-probe: fail code=");
    log_dec(code);
    log_char('\n');
    process_exit(code);
    __builtin_trap();
}

static long pio_write_byte(long grant, uint64_t offset, uint8_t value)
{
    return zero_experimental_x86_64_pio_write((uint64_t)grant, offset, 1, value);
}

static long pio_read_byte(long grant, uint64_t offset)
{
    return zero_experimental_x86_64_pio_read((uint64_t)grant, offset, 1);
}

static long open_serial_port(long pio_space, uint16_t port, int configure,
        ones_serial_t *out)
{
    zero_experimental_resource_grant_create_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
        .base = port,
        .length = 8,
        .rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK,
    };
    long grant = zero_experimental_resource_grant_create((uint64_t)pio_space, &request);
    if (grant < 0)
        return grant;
    if (configure) {
        /* 真机 COM1 在 kernel terminal seize 之前还没被设成 115200 8N1；
         * 先把 16550 配好，否则用户态直写 THR 会被 CH340 收成乱码。 */
        (void)pio_write_byte(grant, 1, 0x00); /* IER */
        (void)pio_write_byte(grant, 3, 0x80); /* LCR DLAB */
        (void)pio_write_byte(grant, 0, 0x01); /* DLL */
        (void)pio_write_byte(grant, 1, 0x00); /* DLM */
        (void)pio_write_byte(grant, 3, 0x03); /* LCR 8N1 */
        (void)pio_write_byte(grant, 2, 0xc7); /* FCR */
        (void)pio_write_byte(grant, 4, 0x0b); /* MCR */
    }
    ones_serial_bind(out, grant);
    out->space = pio_space;
    return grant;
}

static int open_log(void)
{
    long pio_space = zero_experimental_resource_grant_root_open(ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO);
    if (pio_space < 0)
        return -1;
    if (open_serial_port(pio_space, COM1_PORT, 1, &g_log_com1) < 0)
        g_log_com1.grant = -1;
    if (open_serial_port(pio_space, COM2_PORT, 0, &g_log_com2) < 0)
        g_log_com2.grant = -1;
    return (g_log_com1.grant < 0 && g_log_com2.grant < 0) ? -1 : 0;
}

#ifdef IGFX_PROBE_SERIAL_NEXT
#ifndef IGFX_PROBE_MODESET_EDID_INTERACTIVE
static uint32_t g_probe_step;

static void serial_drain_rx(void)
{
    ones_serial_t *ports[2] = { &g_log_com1, &g_log_com2 };
    for (unsigned p = 0; p < 2u; p++) {
        ones_serial_t *port = ports[p];
        if (port->grant < 0)
            continue;
        for (unsigned n = 0; n < 64u; n++) {
            long lsr = pio_read_byte(port->grant, 5);
            if (lsr < 0 || lsr == 0xff || !(lsr & 0x01))
                break;
            (void)pio_read_byte(port->grant, 0);
        }
    }
}
#endif

static uint8_t serial_wait_rx(void)
{
    ones_serial_t *ports[2] = { &g_log_com1, &g_log_com2 };
    for (;;) {
        for (unsigned p = 0; p < 2u; p++) {
            ones_serial_t *port = ports[p];
            if (port->grant < 0)
                continue;
            long lsr = pio_read_byte(port->grant, 5);
            if (lsr < 0 || lsr == 0xff || !(lsr & 0x01))
                continue;
            long value = pio_read_byte(port->grant, 0);
            if (value < 0)
                continue;
            uint8_t byte = (uint8_t)value;
            /* 串口终端按回车可能送 CR/LF；只把可见字节/控制字节当 kick。 */
            if (byte == '\r' || byte == '\n')
                continue;
            return byte;
        }
    }
}

#ifdef IGFX_PROBE_MODESET_EDID_INTERACTIVE
static int serial_poll_byte(uint8_t *out)
{
    ones_serial_t *ports[2] = { &g_log_com1, &g_log_com2 };
    for (unsigned p = 0; p < 2u; p++) {
        ones_serial_t *port = ports[p];
        if (port->grant < 0)
            continue;
        long lsr = pio_read_byte(port->grant, 5);
        if (lsr < 0 || lsr == 0xff || !(lsr & 0x01))
            continue;
        long value = pio_read_byte(port->grant, 0);
        if (value < 0)
            continue;
        *out = (uint8_t)value;
        return 1;
    }
    return 0;
}

static int serial_poll_byte_timeout(uint32_t spins, uint8_t *out)
{
    for (uint32_t i = 0; i < spins; i++)
        if (serial_poll_byte(out))
            return 1;
    return 0;
}

/* 返回 1=Up, 2=Down, 3=q；其它字节忽略。picocom/终端方向键是 ESC [ A/B。 */
static int probe_get_key(void)
{
    for (;;) {
        uint8_t byte = serial_wait_rx();
        if (byte == 0x1bu) {
            uint8_t second = 0;
            if (!serial_poll_byte_timeout(50000u, &second))
                continue;
            if (second != '[' && second != 'O')
                continue;
            uint8_t third = 0;
            if (!serial_poll_byte_timeout(50000u, &third))
                continue;
            if (third == 'A')
                return 1;
            if (third == 'B')
                return 2;
            continue;
        }
        if (byte == 'q' || byte == 'Q')
            return 3;
    }
}
#endif

#ifndef IGFX_PROBE_MODESET_EDID_INTERACTIVE
static void probe_next(const char *tag)
{
    serial_drain_rx();
    g_probe_step++;
    log_text("probe: step=");
    log_dec(g_probe_step);
    log_text(" tag=");
    log_text(tag);
    log_char('\n');
    log_text("probe: WAIT ");
    log_dec(g_probe_step);
    log_text(" ");
    log_text(tag);
    log_char('\n');
    uint8_t byte = serial_wait_rx();
    log_text("probe: GO ");
    log_dec(g_probe_step);
    log_text(" byte=0x");
    log_hex(byte, 2);
    log_char('\n');
}
#endif
#else
static void probe_next(const char *tag)
{
    (void)tag;
}
#endif

static uint32_t probe_frame_count(const igfx_mmio_t *mmio)
{
    for (uint32_t spin = 0; spin < 1000u; spin++) {
        uint32_t c1 = igfx_mmio_read32(mmio, 0x70040u) & 0xffffu;
        uint32_t c2 = igfx_mmio_read32(mmio, 0x70040u) & 0xffffu;
        if (c1 == c2)
            return c1;
    }
    return 0u;
}

static uint64_t probe_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static int __attribute__((unused)) probe_wait_frames(const igfx_mmio_t *mmio,
        uint32_t frames, uint32_t *iters_out, uint64_t *cycles_out)
{
    uint64_t start_tsc = probe_rdtsc();
    uint32_t last = probe_frame_count(mmio);
    uint32_t got = 0u;
    uint32_t i;
    for (i = 0u; i < 8000000u; i++) {
        uint32_t current = probe_frame_count(mmio);
        if (current != last) {
            got += (current - last) & 0xffffu;
            last = current;
            if (got >= frames) {
                if (iters_out)
                    *iters_out = i;
                if (cycles_out)
                    *cycles_out = probe_rdtsc() - start_tsc;
                return 0;
            }
        }
    }
    if (iters_out)
        *iters_out = i;
    if (cycles_out)
        *cycles_out = probe_rdtsc() - start_tsc;
    return -1;
}

static int log_vbt_block(void *opaque, uint8_t id, const uint8_t *data,
        uint16_t size)
{
    uint32_t *count = opaque;
    (void)data;
    log_text("probe: block id=");
    log_dec(id);
    log_text(" data=");
    log_dec(size);
    log_char('\n');
    (*count)++;
    return 0;
}

#if defined(IGFX_PROBE_SERIAL_NEXT) && defined(IGFX_PROBE_MODESET_EDID_INTERACTIVE)
#define PROBE_MODE_MAX 32u

typedef struct probe_mode {
    igfx_gen9_timing_t timing;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t refresh;
} probe_mode_t;

static uint32_t probe_mode_refresh(const igfx_gen9_timing_t *t)
{
    uint64_t htotal = (uint64_t)t->hdisplay + t->hblank;
    uint64_t vtotal = (uint64_t)t->vdisplay + t->vblank;
    uint64_t pixels = htotal * vtotal;
    if (pixels == 0u)
        return 0u;
    uint64_t numerator = (uint64_t)t->pixel_clock_khz * 1000u;
    return (uint32_t)((numerator + pixels / 2u) / pixels);
}

static uint32_t probe_build_modes(const igfx_gen9_display_t *display,
        const igfx_gen9_edid_info_t *info, probe_mode_t *modes, uint32_t max)
{
    uint32_t count = 0u;
    for (uint32_t i = 0; i < info->timing_count; i++) {
        const igfx_gen9_timing_t *t = &info->timings[i];
        if (t->interlace || t->pixel_clock_khz == 0u)
            continue;
        uint32_t width = t->hdisplay;
        uint32_t height = t->vdisplay;
        if (width < 64u || height < 64u || width > 4096u || height > 4096u)
            continue;
        uint32_t pitch = (width * 4u + 63u) & ~63u;
        if (height > display->height || pitch > display->pitch
                || (uint64_t)pitch * height > display->fb_size)
            continue;
        uint32_t refresh = probe_mode_refresh(t);
        uint32_t found = UINT32_MAX;
        for (uint32_t j = 0; j < count; j++) {
            if (modes[j].width == width && modes[j].height == height) {
                found = j;
                break;
            }
        }
        if (found != UINT32_MAX) {
            uint32_t old_delta = modes[found].refresh > 60u
                ? modes[found].refresh - 60u : 60u - modes[found].refresh;
            uint32_t new_delta = refresh > 60u ? refresh - 60u : 60u - refresh;
            if (new_delta < old_delta) {
                modes[found].timing = *t;
                modes[found].refresh = refresh;
                modes[found].pitch = pitch;
            }
            continue;
        }
        if (count >= max)
            break;
        modes[count] = (probe_mode_t) {
            .timing = *t,
            .width = width,
            .height = height,
            .pitch = pitch,
            .refresh = refresh,
        };
        count++;
    }
    /* 大分辨率在前，方便从 preferred 往下遍历。 */
    for (uint32_t i = 1u; i < count; i++) {
        probe_mode_t key = modes[i];
        uint64_t key_area = (uint64_t)key.width * key.height;
        uint32_t j = i;
        while (j > 0u) {
            uint64_t prev_area = (uint64_t)modes[j - 1u].width
                * modes[j - 1u].height;
            if (prev_area > key_area
                    || (prev_area == key_area
                        && modes[j - 1u].width >= key.width))
                break;
            modes[j] = modes[j - 1u];
            j--;
        }
        modes[j] = key;
    }
    return count;
}

static void probe_mode_fill(igfx_gen9_display_t *display, uint64_t surface,
        const probe_mode_t *mode, uint32_t color)
{
    volatile uint32_t *base =
        (volatile uint32_t *)(display->fb.base + surface);
    uint32_t row_words = mode->pitch / 4u;
    for (uint32_t row = 0; row < mode->height; row++) {
        volatile uint32_t *line = base + (uint64_t)row * row_words;
        for (uint32_t col = 0; col < mode->width; col++)
            line[col] = color;
    }
}

static int probe_mode_apply(igfx_gen9_display_t *display,
        const probe_mode_t *mode, uint32_t index)
{
    probe_mode_fill(display, display->surface_b, mode,
        UINT32_C(0x0000ff00));
    int ret = igfx_gen9_modeset_apply_mode(display, &mode->timing,
        mode->width, mode->height, display->surface_b);
    log_text("probe: interactive-apply idx=");
    log_dec(index);
    log_text(" ");
    log_dec(mode->width);
    log_char('x');
    log_dec(mode->height);
    log_text(" px=");
    log_dec(mode->timing.pixel_clock_khz);
    log_text(" ret=");
    log_dec(ret < 0 ? (uint64_t)(-ret) : 0u);
    log_text(" cfgcr1=0x");
    log_hex(igfx_mmio_read32(&display->mmio, 0x6c040u), 8);
    log_text(" cfgcr2=0x");
    log_hex(igfx_mmio_read32(&display->mmio, 0x6c044u), 8);
    log_text(" dpll=0x");
    log_hex(igfx_mmio_read32(&display->mmio, 0x6c060u), 8);
    log_text(" pipestat=0x");
    log_hex(igfx_mmio_read32(&display->mmio, 0x70024u), 8);
    log_char('\n');
    if (ret == 0) {
        uint32_t fi = 0u;
        uint64_t fc = 0u;
        int fok = probe_wait_frames(&display->mmio, 4u, &fi, &fc);
        igfx_gen9_pipe_state_t state;
        int have_state = igfx_gen9_modeset_read(display, &state) == 0;
        log_text("probe: interactive-frame ok=");
        log_dec(fok == 0 ? 1u : 0u);
        log_text(" iters=");
        log_dec(fi);
        if (have_state) {
            log_text(" h=");
            log_dec(state.timing.hdisplay);
            log_text(" v=");
            log_dec(state.timing.vdisplay);
            log_text(" hb=");
            log_dec(state.timing.hblank);
            log_text(" vb=");
            log_dec(state.timing.vblank);
        }
        log_char('\n');
    }
    return ret;
}
#endif

#ifdef IGFX_PROBE_FLIP_EVENTS
static uint32_t probe_surface_sample(const igfx_gen9_display_t *display,
        const igfx_gen9_surface_t *surface, uint32_t x, uint32_t y)
{
    volatile uint32_t *base = (volatile uint32_t *)
        (display->fb.base + surface->gtt_offset);
    return base[(uint64_t)y * (surface->pitch / 4u) + x];
}
#endif

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes)
{
    zero_experimental_construction_bootstrap_facts_t facts;
    if (!bootstrap
            || zero_experimental_construction_bootstrap_open(
                (const void *)bootstrap, (size_t)bytes, &facts) != 0
            || !facts.root_quota_domain || facts.page_size != ZERO_PAGE_SIZE)
        process_exit(101);
    if (open_log() != 0)
        process_exit(0x7f0);

    const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
        zero_experimental_construction_bootstrap_find(
            (const void *)bootstrap,
            ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW, NULL);
    if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
            || !fw->handle)
        fail(102);

    uint64_t window = 0;
    if (zero_experimental_pci_window_open(fw->handle, 0, &window) != 0
            || !window)
        fail(103);
    zero_experimental_pci_window_descriptor_t descriptor;
    if (zero_experimental_pci_window_describe(window, &descriptor)
            != (int64_t)sizeof(descriptor)
            || descriptor.size != sizeof(descriptor)
            || descriptor.length < ECAM_MAP_BYTES)
        fail(104);
    if (zero_experimental_pci_window_map(window, 0, ECAM_MAP_BYTES, ECAM_VA)
            != 0)
        fail(105);

    volatile uint32_t *ecam = (volatile uint32_t *)(uintptr_t)ECAM_VA;
    log_text("probe: ecam start_bus=");
    log_dec(descriptor.start_bus);
    log_text(" end_bus=");
    log_dec(descriptor.end_bus);
    log_text(" length=0x");
    log_hex(descriptor.length, 8);
    log_char('\n');
    for (uint32_t bus = 0; bus < ECAM_BUSES; bus++) {
      for (uint32_t d = 0; d < 32u; d++) {
        for (uint32_t f = 0; f < 8u; f++) {
            uint64_t base = (uint64_t)bus * (UINT64_C(0x100000) / 4u)
                + (uint64_t)d * (IGFX_GEN9_PCI_ECAM_DEVICE_BYTES / 4u)
                + (uint64_t)f * (IGFX_GEN9_PCI_ECAM_FUNCTION_BYTES / 4u);
            uint32_t id = ecam[base];
            if ((id & 0xffffu) == 0xffffu)
                continue;
            uint32_t class_rev = ecam[base + 2u];
            if (((class_rev >> 24) & 0xffu) != 3u)
                continue;
            log_text("probe: pci display ");
            log_dec(bus);
            log_char(':');
            log_dec(d);
            log_char('.');
            log_dec(f);
            log_text(" id=");
            log_hex(id & 0xffffu, 4);
            log_char(':');
            log_hex(id >> 16, 4);
            log_char('\n');
        }
      }
    }
    igfx_gen9_pci_device_t gpu;
    if (igfx_gen9_pci_find_display(ecam, 0, &gpu) != 0) {
        (void)zero_experimental_pci_window_unmap(window, ECAM_VA,
            ECAM_MAP_BYTES);
        fail(106);
    }
    if (zero_experimental_pci_window_unmap(window, ECAM_VA, ECAM_MAP_BYTES)
            != 0)
        fail(107);
    if (zero_cap_close(window))
        fail(107);

    log_text("probe: gpu=");
    log_dec(gpu.bus);
    log_char(':');
    log_dec(gpu.device);
    log_char('.');
    log_dec(gpu.function);
    log_text(" id=");
    log_hex(gpu.vendor_id, 4);
    log_char(':');
    log_hex(gpu.device_id, 4);
    log_text(" class=");
    log_dec(gpu.class_code);
    log_text(" cmd=");
    log_hex(gpu.command, 4);
    log_char('\n');
    log_text("probe: bar0=0x");
    log_hex(gpu.bar0, 16);
    log_text(" bar2=0x");
    log_hex(gpu.bar2, 16);
    log_text(" asls=0x");
    log_hex(gpu.asls, 8);
    log_char('\n');
    log_text("probe: ggc=0x");
    log_hex(gpu.ggc, 8);
    log_text(" bsm=0x");
    log_hex(gpu.bsm, 8);
    log_text(" tolud=0x");
    log_hex(gpu.tolud, 16);
    log_char('\n');

    igfx_gen9_display_t display;
    int display_ret = igfx_gen9_display_open(&gpu, &display);
    if (display_ret != 0)
        fail(400 + (uint64_t)(-display_ret));
    log_text("probe: igfx domain lease=");
    log_dec((uint64_t)(int64_t)display.lease);
    log_text("\n");
    igfx_mmio_t mmio = display.mmio;
    igfx_mmio_t gtt = display.gtt;
    for (uint32_t i = 0; i < 4; i++) {
        log_text("probe: gtt[");
        log_dec(i);
        log_text("]=0x");
        log_hex(igfx_mmio_read32(&gtt, i * 8u), 8);
        log_char('/');
        log_hex(igfx_mmio_read32(&gtt, i * 8u + 4u), 8);
        log_char('\n');
    }
    {
        static const struct {
            uint32_t offset;
            const char *name;
        } registers[] = {
            { 0x00009840u, "sb_chicken" },
            { 0x00042000u, "fuse_status" },
            { 0x00045008u, "fuse_strap" },
            { 0x00045400u, "pwr_well_ctl1" },
            { 0x00045404u, "pwr_well_ctl2" },
            { 0x00046000u, "cdclk_ctl" },
            { 0x00046010u, "dpll_ddi_a" },
            { 0x00046014u, "dpll_ddi_b" },
            { 0x00046040u, "dpll_ddi_c" },
            { 0x00046060u, "dpll_ddi_d" },
            { 0x00046408u, "nde_rstwrn" },
            { 0x0006c040u, "dpll1_cfgcr1" },
            { 0x0006c044u, "dpll1_cfgcr2" },
            { 0x0006c048u, "dpll2_cfgcr1" },
            { 0x0006c04cu, "dpll2_cfgcr2" },
            { 0x0006c050u, "dpll3_cfgcr1" },
            { 0x0006c054u, "dpll3_cfgcr2" },
            { 0x0006c058u, "dpll_ratio" },
            { 0x0006c05cu, "dpll_ctrl2" },
            { 0x0006c060u, "dpll_status" },
            { 0x0004f018u, "swf_ilk6" },
            { 0x0004f060u, "swf_ilk24" },
            { 0x0004f074u, "swf_ilk29" },
            { 0x00070008u, "pipe_a_conf" },
            { 0x00071008u, "pipe_b_conf" },
            { 0x00072008u, "pipe_c_conf" },
            { 0x0007f008u, "pipe_edp_conf" },
            { 0x0006001cu, "pipe_a_src" },
            { 0x0006101cu, "pipe_b_src" },
            { 0x0006201cu, "pipe_c_src" },
            { 0x00060400u, "trans_a_conf" },
            { 0x00061400u, "trans_b_conf" },
            { 0x00062400u, "trans_c_conf" },
            { 0x00070180u, "plane_a_ctl" },
            { 0x00071180u, "plane_b_ctl" },
            { 0x00072180u, "plane_c_ctl" },
            { 0x0007019cu, "plane_a_surf" },
            { 0x0007119cu, "plane_b_surf" },
            { 0x0007219cu, "plane_c_surf" },
            { 0x0007239cu, "plane_c_surf_bug" },
            { 0x00070044u, "pipe_a_flipcount" },
            { 0x00070048u, "pipe_a_frmtmstmp" },
            { 0x00043208u, "fbc_ctl_a" },
            { 0x00043210u, "fbc_status_a" },
            { 0x00043248u, "fbc_ctl_b" },
            { 0x00043250u, "fbc_status_b" },
            { 0x00041000u, "vga_ctrl" },
            { 0x00071400u, "vga_ctrl_legacy" },
            { 0x0006f400u, "trans_edp_conf" },
            { 0x00064200u, "ddi_buf_ctl_c" },
            { 0x00064300u, "ddi_buf_ctl_d" },
            { 0x00064400u, "ddi_buf_ctl_e" },
            { 0x00064500u, "ddi_buf_ctl_f" },
            { 0x00070198u, "plane_a_keymsk" },
            { 0x000c2014u, "sfuse_strap" },
            { 0x000c4000u, "sde_isr" },
            { 0x000c4008u, "sde_iir" },
            { 0x000c4030u, "shotplug_ctl" },
            { 0x000c403cu, "shotplug_ctl2" },
            { 0x000c7200u, "pp_status" },
            { 0x000c7204u, "pp_control" },
            { 0x00060000u, "h_total_a" },
            { 0x00060004u, "h_blank_a" },
            { 0x00060008u, "h_sync_a" },
            { 0x0006000cu, "v_total_a" },
            { 0x00060010u, "v_blank_a" },
            { 0x00060014u, "v_sync_a" },
            { 0x00060404u, "trans_a_conf2" },
            { 0x00070030u, "pipe_a_misc" },
            { 0x0007018cu, "plane_a_pos" },
            { 0x00070190u, "plane_a_size" },
            { 0x00070188u, "plane_a_stride" },
            { 0x00070194u, "plane_a_keyval" },
            { 0x00070184u, "plane_a_dspaddr" },
            { 0x000701a4u, "plane_a_offset" },
            { 0x000701acu, "plane_a_surflive" },
            { 0x00070280u, "plane_2a_ctl" },
            { 0x0007029cu, "plane_2a_surf" },
            { 0x00070380u, "plane_3a_ctl" },
            { 0x0007039cu, "plane_3a_surf" },
            { 0x00070080u, "cursor_a_ctl" },
            { 0x00070084u, "cursor_a_base" },
            { 0x00064000u, "ddi_buf_ctl_a" },
            { 0x00064100u, "ddi_buf_ctl_b" },
        };
        for (size_t i = 0; i < sizeof(registers) / sizeof(registers[0]); i++) {
            log_text("probe: mmio ");
            log_text(registers[i].name);
            log_text("=0x");
            log_hex(igfx_mmio_read32(&mmio, registers[i].offset), 8);
            log_char('\n');
        }
    }

    uint32_t vga_ctrl = igfx_mmio_read32(&mmio, 0x41000u);
    log_text("probe: vga ctrl=0x");
    log_hex(vga_ctrl, 8);
    if (!(vga_ctrl & UINT32_C(0x80000000))) {
        igfx_mmio_write32(&mmio, 0x41000u, vga_ctrl | UINT32_C(0x80000000));
        log_text(" disabled");
    }
    log_text(" readback=0x");
    log_hex(igfx_mmio_read32(&mmio, 0x41000u), 8);
    log_char('\n');

    igfx_gen9_opregion_t opregion;
    int opret = igfx_gen9_opregion_open(fw->handle, fw->region_count, gpu.asls,
        &opregion);
    if (opret != 0)
        fail(200 + (uint64_t)(-opret));

    log_text("probe: opregion src=");
    log_text(opregion.source == IGFX_GEN9_OPREGION_SOURCE_FWMW ? "fwmw" : "mmio");
    log_text(" size_kb=");
    log_dec(opregion.size_kb);
    log_text(" ver=");
    log_dec((opregion.version >> 8) & 0xffu);
    log_char('.');
    log_dec(opregion.version & 0xffu);
    log_text(" mboxes=0x");
    log_hex(opregion.mboxes, 8);
    log_text(" vbt_ext=");
    log_dec((uint64_t)opregion.vbt_extended);
    log_text(" vbt_len=");
    log_dec((uint64_t)opregion.vbt_length);
    log_char('\n');

    igfx_gen9_vbt_t vbt;
    int vbtret = igfx_gen9_vbt_parse(opregion.vbt, opregion.vbt_length, &vbt);
    if (vbtret != 0)
        fail(300 + (uint64_t)(-vbtret));

    log_text("probe: vbt ver=");
    log_dec(vbt.version);
    log_text(" hdr=");
    log_dec(vbt.header_size);
    log_text(" size=");
    log_dec(vbt.vbt_size);
    log_text(" bdb_off=");
    log_dec(vbt.bdb_offset);
    log_text(" bdb_ver=");
    log_dec(vbt.bdb_version);
    log_text(" bdb_hdr=");
    log_dec(vbt.bdb_header_size);
    log_text(" bdb_size=");
    log_dec(vbt.bdb_size);
    log_char('\n');

    uint32_t block_count = 0;
    if (igfx_gen9_vbt_for_each_block(&vbt, log_vbt_block, &block_count) != 0)
        fail(310);
    log_text("probe: blocks=");
    log_dec(block_count);
    log_char('\n');

    size_t child_count = igfx_gen9_vbt_child_device_count(&vbt);
    log_text("probe: child_devices=");
    log_dec((uint64_t)child_count);
    log_char('\n');
    for (size_t i = 0; i < child_count; i++) {
        igfx_gen9_vbt_child_device_t child;
        if (igfx_gen9_vbt_child_device(&vbt, i, &child) != 0)
            fail(320);
        log_text("probe: child[");
        log_dec((uint64_t)i);
        log_text("] handle=0x");
        log_hex(child.handle, 4);
        log_text(" type=0x");
        log_hex(child.device_type, 4);
        log_text(" dvo=");
        log_dec(child.dvo_port);
        log_text(" ddc=");
        log_dec(child.ddc_pin);
        log_text(" flags=0x");
        log_hex(child.flags, 2);
        log_text(" support=0x");
        log_hex(child.support_flags, 2);
        log_text(" aux=");
        log_dec(child.aux_channel);
        log_char('\n');
    }

    /* 复用 firmware 已经配置好的 plane A，只验证 BAR2 aperture、pitch 和
     * framebuffer 内存可写；这一片还不是自主 modeset。 */
    igfx_mmio_t fb = display.fb;
    uint32_t fb_width = display.width;
    uint32_t fb_height = display.height;
    uint32_t fb_pitch = display.pitch;
    log_text("probe: fb geom w=");
    log_dec(fb_width);
    log_text(" h=");
    log_dec(fb_height);
    log_text(" stride=0x");
    log_hex(display.stride, 8);
    log_text(" pitch=");
    log_dec(fb_pitch);
    log_text(" tiled=");
    log_dec(display.tiled);
    log_char('\n');
    if (fb_width < 64u || fb_width > 8192u || fb_height < 64u
            || fb_height > 8192u || fb_pitch < fb_width * 4u
            || (uint64_t)fb_pitch * fb_height > fb.length)
        fail(420);
    igfx_gen9_pipe_state_t pipe_state;
    if (igfx_gen9_modeset_read(&display, &pipe_state) != 0)
        fail(430);
    log_text("probe: timing px=");
    log_dec(pipe_state.timing.pixel_clock_khz);
    log_text(" h=");
    log_dec(pipe_state.timing.hdisplay);
    log_text(" hb=");
    log_dec(pipe_state.timing.hblank);
    log_text(" hs=");
    log_dec(pipe_state.timing.hsync_start);
    log_text(" hw=");
    log_dec(pipe_state.timing.hsync_width);
    log_text(" v=");
    log_dec(pipe_state.timing.vdisplay);
    log_text(" vb=");
    log_dec(pipe_state.timing.vblank);
    log_text(" vs=");
    log_dec(pipe_state.timing.vsync_start);
    log_text(" vw=");
    log_dec(pipe_state.timing.vsync_width);
    log_text(" il=");
    log_dec(pipe_state.timing.interlace);
    log_text(" hp=");
    log_dec(pipe_state.timing.hsync_polarity);
    log_text(" vp=");
    log_dec(pipe_state.timing.vsync_polarity);
    log_text(" port=");
    log_dec(pipe_state.port);
    log_text(" mode=");
    log_dec(pipe_state.mode);
    log_char('\n');
#ifdef IGFX_PROBE_MODESET_REPLAY
    {
        uint32_t cfgcr1_old = igfx_mmio_read32(&mmio, 0x6c040u);
        uint32_t cfgcr2_old = igfx_mmio_read32(&mmio, 0x6c044u);
        uint32_t cfgcr1_calc = 0;
        uint32_t cfgcr2_calc = 0;
        int calc_ret = igfx_gen9_modeset_pll_calc(
            pipe_state.timing.pixel_clock_khz, cfgcr1_old, cfgcr2_old,
            &cfgcr1_calc, &cfgcr2_calc);
        uint32_t match = (calc_ret == 0 && cfgcr1_old == cfgcr1_calc
            && cfgcr2_old == cfgcr2_calc) ? 1u : 0u;
        log_text("probe: pll-calc ok=");
        log_dec(calc_ret == 0 ? 1u : 0u);
        log_text(" old1=0x");
        log_hex(cfgcr1_old, 8);
        log_text(" new1=0x");
        log_hex(cfgcr1_calc, 8);
        log_text(" old2=0x");
        log_hex(cfgcr2_old, 8);
        log_text(" new2=0x");
        log_hex(cfgcr2_calc, 8);
        log_text(" match=");
        log_dec(match);
        log_char('\n');
        if (match != 0u) {
            uint32_t pll_status = 0;
            int write_ret = igfx_gen9_modeset_pll_rewrite_same(&display,
                pipe_state.timing.pixel_clock_khz, &pll_status);
            log_text("probe: pll-rewrite ret=");
            log_dec(write_ret < 0 ? (uint64_t)(-write_ret) : 0u);
            log_text(" status=0x");
            log_hex(pll_status, 8);
            log_char('\n');
            if (write_ret != 0)
                fail(470 + (uint64_t)(-write_ret));
        }
    }
#endif

    uint64_t fb_size = display.fb_size;
    uint64_t surf_b = (fb_size + UINT64_C(0xfff)) & ~UINT64_C(0xfff);
    uint64_t b_page = surf_b >> 12;
    uint64_t pages = (fb_size + UINT64_C(0xfff)) >> 12;
    log_text("probe: db size=");
    log_dec(fb_size);
    log_text(" B=0x");
    log_hex(surf_b, 8);
    log_text(" b_page=0x");
    log_hex(b_page, 8);
    log_text(" pages=");
    log_dec(pages);
    log_char('\n');
    uint32_t gvalid = 1u;
    uint32_t gcontig = 1u;
    uint32_t gfirst = 0u;
    uint32_t glast = 0u;
    uint32_t bad_idx = 0u;
    uint32_t prev_phys = 0u;
    for (uint64_t i = 0; i < pages; i++) {
        uint32_t entry = igfx_mmio_read32(&gtt,
            (uint32_t)((b_page + i) * 8u));
        if ((entry & 1u) == 0u || (entry & UINT32_C(0xfffff000)) == 0u) {
            gvalid = 0u;
            bad_idx = (uint32_t)i;
            break;
        }
        uint32_t phys = entry & UINT32_C(0xfffff000);
        if (i == 0u) {
            gfirst = entry;
        } else if (phys != prev_phys + 0x1000u) {
            gcontig = 0u;
            bad_idx = (uint32_t)i;
            glast = prev_phys;
            break;
        }
        prev_phys = phys;
        glast = entry;
    }
    log_text("probe: db gtt valid=");
    log_dec(gvalid);
    log_text(" contig=");
    log_dec(gcontig);
    log_text(" first=0x");
    log_hex(gfirst, 8);
    log_text(" last=0x");
    log_hex(glast, 8);
    log_text(" bad=");
    log_dec(bad_idx);
    log_char('\n');
    if (!gvalid || !gcontig) {
        log_text("probe: db-abort-gtt\n");
        process_exit(0);
    }
#if !defined(IGFX_PROBE_MODESET_SEQUENCE) && !defined(IGFX_PROBE_MODESET_EDID) && !defined(IGFX_PROBE_FLIP_EVENTS)
    probe_next("ready");
    igfx_gen9_display_fill(&display, display.surface_a, UINT32_C(0x0000ff00));
    static const uint32_t bars[8] = {
        0x00ffffffu, 0x0000ffffu, 0x00ff00ffu, 0x00ff0000u,
        0x000000ffu, 0x0000ff00u, 0x00ffff00u, 0x00000000u,
    };
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t x0 = (fb_width * i) / 8u;
        uint32_t x1 = (fb_width * (i + 1u)) / 8u;
        igfx_gen9_display_fill_rect(&display, display.surface_b, x0, 0u,
            x1 - x0, fb_height, bars[i]);
    }
    igfx_gen9_display_program_plane(&display, display.surface_b);
    for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
        __asm__ volatile("");
    log_text("probe: plane program surf=0x");
    log_hex(display.surface_b, 8);
    log_text(" ctl=0x");
    log_hex(igfx_mmio_read32(&mmio, 0x70180u), 8);
    log_text(" size=0x");
    log_hex(igfx_mmio_read32(&mmio, 0x70190u), 8);
    log_text(" stride=0x");
    log_hex(igfx_mmio_read32(&mmio, 0x70188u), 8);
    log_text(" src=0x");
    log_hex(igfx_mmio_read32(&mmio, 0x6001cu), 8);
    log_text(" live=0x");
    log_hex(igfx_gen9_display_surflive(&display), 8);
    log_char('\n');
    log_text("probe: db write A=0x");
    log_hex(igfx_mmio_read32(&fb, 0), 8);
    log_text(" B=0x");
    log_hex(igfx_mmio_read32(&fb, (uint32_t)surf_b), 8);
    log_char('\n');
    probe_next("plane-b");
    uint32_t surf_b32 = (uint32_t)surf_b;
    static const char *const flip_tags[4] = { "flip-0", "flip-1", "flip-2", "flip-3" };
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t target = (i & 1u) ? surf_b32 : 0u;
        igfx_gen9_display_flip(&display, target);
        for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
            __asm__ volatile("");
        log_text("probe: db flip ");
        log_dec(i);
        log_text(" surf=0x");
        log_hex(target, 8);
        log_text(" live=0x");
        log_hex(igfx_gen9_display_surflive(&display), 8);
        log_char('\n');
        probe_next(flip_tags[i]);
    }
    uint64_t gtt_entries = gtt.length / 8u;
    uint64_t alias_idx = pages * 2u;
    if (alias_idx + pages > gtt_entries) {
        log_text("probe: gtt-alias-skip\n");
        process_exit(0);
    }
    log_text("probe: gtt old[0]=0x");
    log_hex(igfx_mmio_read32(&gtt, (uint32_t)(alias_idx * 8u)), 8);
    log_text(" old[1]=0x");
    log_hex(igfx_mmio_read32(&gtt, (uint32_t)((alias_idx + 1u) * 8u)), 8);
    log_text(" old[last]=0x");
    log_hex(igfx_mmio_read32(&gtt,
        (uint32_t)((alias_idx + pages - 1u) * 8u)), 8);
    log_char('\n');
    uint32_t phys_a0 = igfx_mmio_read32(&gtt, 0) & UINT32_C(0xfffff000);
    for (uint64_t i = 0; i < pages; i++) {
        uint32_t entry = (phys_a0 + (uint32_t)(i * 0x1000u)) | 1u;
        igfx_mmio_write32(&gtt, (uint32_t)((alias_idx + i) * 8u), entry);
    }
    uint32_t alias_surf = (uint32_t)(alias_idx << 12);
    for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
        __asm__ volatile("");
    log_text("probe: gtt alias surf=0x");
    log_hex(alias_surf, 8);
    log_text(" read=0x");
    log_hex(igfx_mmio_read32(&fb, alias_surf), 8);
    log_text(" gtt0=0x");
    log_hex(igfx_mmio_read32(&gtt, (uint32_t)(alias_idx * 8u)), 8);
    log_char('\n');
    igfx_gen9_display_flip(&display, alias_surf);
    for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
        __asm__ volatile("");
    log_text("probe: gtt alias live=0x");
    log_hex(igfx_gen9_display_surflive(&display), 8);
    log_char('\n');
    probe_next("gtt-alias");
    igfx_gen9_display_flip(&display, display.surface_b);
    for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
        __asm__ volatile("");
    log_text("probe: final surf=0x");
    log_hex(display.surface_b, 8);
    log_text(" live=0x");
    log_hex(igfx_gen9_display_surflive(&display), 8);
    log_char('\n');
    probe_next("final");
    log_text("probe: gtt-alias-done\n");
#ifdef IGFX_PROBE_GPGPU
    {
        int bench_fail = 0;
        struct {
            const char *name;
            const uint8_t *kernel;
            uint32_t bytes;
            uint32_t floats_per_thread;
        } cases[4] = {
            { "v1", igfx_gen9_saxpy2_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_saxpy2_simd32_kernel), 1u },
            { "v4", igfx_gen9_saxpy2_v4_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_saxpy2_v4_simd32_kernel), 4u },
            { "v4x8", igfx_gen9_saxpy2_v4x8_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_saxpy2_v4x8_simd32_kernel), 32u },
            { "gs8", igfx_gen9_saxpy2_gs8_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_saxpy2_gs8_simd32_kernel), 32u },
        };
        log_text("probe: bench-start\n");
        for (uint32_t bc = 0u; bc < 4u; bc++) {
            igfx_gen9_gpgpu_bench_t sb;
            int bret = igfx_gen9_gpgpu_run_saxpy(&display,
                cases[bc].kernel, cases[bc].bytes,
                IGFX_GEN9_GPGPU_BENCH_ELEMS, cases[bc].floats_per_thread,
                &sb);
            log_text("probe: bench ");
            log_text(cases[bc].name);
            log_text(" ret=");
            log_dec(bret < 0 ? (uint64_t)(-bret) : 0u);
            log_text(" pool_err=");
            log_dec(sb.pool_error < 0 ? (uint64_t)(-sb.pool_error) : 0u);
            log_text(" open_err=");
            log_dec(sb.open_error < 0 ? (uint64_t)(-sb.open_error) : 0u);
            log_text(" submit=");
            log_dec(sb.submit < 0 ? 99u : 0u);
            log_text(" marker=");
            log_dec(sb.marker);
            log_text(" groups=");
            log_dec(sb.groups);
            log_text(" count=");
            log_dec(sb.count);
            log_text(" fpt=");
            log_dec(sb.floats_per_thread);
            log_text(" tsc=");
            log_dec(sb.tsc_best);
            log_text(" [");
            log_dec(sb.tsc_rep[0]);
            log_char(' ');
            log_dec(sb.tsc_rep[1]);
            log_char(' ');
            log_dec(sb.tsc_rep[2]);
            log_text("]");
            log_text(" bad=");
            log_dec(sb.bad);
            log_text(" first_bad=");
            log_dec(sb.first_bad_index);
            log_text("/0x");
            log_hex(sb.first_bad_got, 8);
            log_text("/0x");
            log_hex(sb.first_bad_want, 8);
            log_char('\n');
            if (bret != 0 || sb.marker == 0u || sb.bad != 0u)
                bench_fail = 1;
        }

        {
            igfx_gen9_gpgpu_bench_t sb;
            int mret = igfx_gen9_gpgpu_run_saxpy_mt(&display,
                igfx_gen9_saxpy2_mt_simd32_kernel,
                (uint32_t)sizeof(igfx_gen9_saxpy2_mt_simd32_kernel),
                IGFX_GEN9_GPGPU_BENCH_ELEMS, 256u, &sb);
            log_text("probe: bench mt ret=");
            log_dec(mret < 0 ? (uint64_t)(-mret) : 0u);
            log_text(" pool_err=");
            log_dec(sb.pool_error < 0 ? (uint64_t)(-sb.pool_error) : 0u);
            log_text(" open_err=");
            log_dec(sb.open_error < 0 ? (uint64_t)(-sb.open_error) : 0u);
            log_text(" submit=");
            log_dec(sb.submit < 0 ? 99u : 0u);
            log_text(" marker=");
            log_dec(sb.marker);
            log_text(" groups=");
            log_dec(sb.groups);
            log_text(" count=");
            log_dec(sb.count);
            log_text(" fpt=");
            log_dec(sb.floats_per_thread);
            log_text(" tsc=");
            log_dec(sb.tsc_best);
            log_text(" [");
            log_dec(sb.tsc_rep[0]);
            log_char(' ');
            log_dec(sb.tsc_rep[1]);
            log_char(' ');
            log_dec(sb.tsc_rep[2]);
            log_text("]");
            log_text(" bad=");
            log_dec(sb.bad);
            log_text(" first_bad=");
            log_dec(sb.first_bad_index);
            log_text("/0x");
            log_hex(sb.first_bad_got, 8);
            log_text("/0x");
            log_hex(sb.first_bad_want, 8);
            log_char('\n');
            if (mret != 0 || sb.marker == 0u || sb.bad != 0u)
                bench_fail = 1;
        }

        {
            igfx_gen9_gpgpu_bench_t sb;
            int lret = igfx_gen9_gpgpu_run_slm_test(&display,
                igfx_gen9_slm_test_simd32_kernel,
                (uint32_t)sizeof(igfx_gen9_slm_test_simd32_kernel), &sb);
            log_text("probe: slm ret=");
            log_dec(lret < 0 ? (uint64_t)(-lret) : 0u);
            log_text(" l3=0x");
            log_hex(sb.l3cntl, 8);
            log_text(" submit=");
            log_dec(sb.submit < 0 ? 99u : 0u);
            log_text(" marker=");
            log_dec(sb.marker);
            log_text(" bad=");
            log_dec(sb.bad);
            log_text(" first_bad=");
            log_dec(sb.first_bad_index);
            log_text("/0x");
            log_hex(sb.first_bad_got, 8);
            log_text("/0x");
            log_hex(sb.first_bad_want, 8);
            log_text(" tsc=");
            log_dec(sb.tsc_best);
            log_char('\n');
            if (lret != 0 || sb.marker == 0u || sb.bad != 0u)
                bench_fail = 1;
        }

        struct {
            const char *name;
            const uint8_t *kernel;
            uint32_t bytes;
            uint32_t groups;
        } scases[2] = {
            { "naive", igfx_gen9_sgemm_naive2_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_sgemm_naive2_simd32_kernel), 2048u },
            { "tile4x4", igfx_gen9_sgemm_tile4x4_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_sgemm_tile4x4_simd32_kernel), 128u },
        };
        log_text("probe: sgemm-start\n");
        for (uint32_t sc = 0u; sc < 2u; sc++) {
            igfx_gen9_gpgpu_bench_t sb;
            int sret = igfx_gen9_gpgpu_run_sgemm(&display,
                scases[sc].kernel, scases[sc].bytes, scases[sc].groups, &sb);
            log_text("probe: sgemm ");
            log_text(scases[sc].name);
            log_text(" ret=");
            log_dec(sret < 0 ? (uint64_t)(-sret) : 0u);
            log_text(" pool_err=");
            log_dec(sb.pool_error < 0 ? (uint64_t)(-sb.pool_error) : 0u);
            log_text(" open_err=");
            log_dec(sb.open_error < 0 ? (uint64_t)(-sb.open_error) : 0u);
            log_text(" submit=");
            log_dec(sb.submit < 0 ? 99u : 0u);
            log_text(" marker=");
            log_dec(sb.marker);
            log_text(" groups=");
            log_dec(sb.groups);
            log_text(" count=");
            log_dec(sb.count);
            log_text(" tsc=");
            log_dec(sb.tsc_best);
            log_text(" [");
            log_dec(sb.tsc_rep[0]);
            log_char(' ');
            log_dec(sb.tsc_rep[1]);
            log_char(' ');
            log_dec(sb.tsc_rep[2]);
            log_text("]");
            log_text(" bad=");
            log_dec(sb.bad);
            log_text(" first_bad=");
            log_dec(sb.first_bad_index);
            log_text("/0x");
            log_hex(sb.first_bad_got, 8);
            log_text("/0x");
            log_hex(sb.first_bad_want, 8);
            log_char('\n');
            if (sret != 0 || sb.marker == 0u || sb.bad != 0u)
                bench_fail = 1;
        }

        {
            igfx_gen9_gpgpu_bench_t sb;
            int sret = igfx_gen9_gpgpu_run_sgemm_slm(&display,
                igfx_gen9_sgemm_slm_simd32_kernel,
                (uint32_t)sizeof(igfx_gen9_sgemm_slm_simd32_kernel),
                64u, &sb);
            log_text("probe: sgemm slm ret=");
            log_dec(sret < 0 ? (uint64_t)(-sret) : 0u);
            log_text(" l3=0x");
            log_hex(sb.l3cntl, 8);
            log_text(" submit=");
            log_dec(sb.submit < 0 ? 99u : 0u);
            log_text(" marker=");
            log_dec(sb.marker);
            log_text(" groups=");
            log_dec(sb.groups);
            log_text(" count=");
            log_dec(sb.count);
            log_text(" tsc=");
            log_dec(sb.tsc_best);
            log_text(" [");
            log_dec(sb.tsc_rep[0]);
            log_char(' ');
            log_dec(sb.tsc_rep[1]);
            log_char(' ');
            log_dec(sb.tsc_rep[2]);
            log_text("]");
            log_text(" bad=");
            log_dec(sb.bad);
            log_text(" first_bad=");
            log_dec(sb.first_bad_index);
            log_text("/0x");
            log_hex(sb.first_bad_got, 8);
            log_text("/0x");
            log_hex(sb.first_bad_want, 8);
            log_char('\n');
            if (sret != 0 || sb.marker == 0u || sb.bad != 0u)
                bench_fail = 1;
        }

        struct {
            const char *name;
            const uint8_t *kernel;
            uint32_t bytes;
            uint32_t groups;
        } icases[2] = {
            { "w", igfx_gen9_int8_dot_w_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_int8_dot_w_simd32_kernel), 128u },
            { "u4", igfx_gen9_int8_dot_u4_simd32_kernel,
              (uint32_t)sizeof(igfx_gen9_int8_dot_u4_simd32_kernel), 128u },
        };
        log_text("probe: int8-start\n");
        for (uint32_t ic = 0u; ic < 2u; ic++) {
            igfx_gen9_gpgpu_bench_t sb;
            int iret = igfx_gen9_gpgpu_run_int8dot(&display,
                icases[ic].kernel, icases[ic].bytes, icases[ic].groups, &sb);
            log_text("probe: int8 ");
            log_text(icases[ic].name);
            log_text(" ret=");
            log_dec(iret < 0 ? (uint64_t)(-iret) : 0u);
            log_text(" pool_err=");
            log_dec(sb.pool_error < 0 ? (uint64_t)(-sb.pool_error) : 0u);
            log_text(" open_err=");
            log_dec(sb.open_error < 0 ? (uint64_t)(-sb.open_error) : 0u);
            log_text(" submit=");
            log_dec(sb.submit < 0 ? 99u : 0u);
            log_text(" marker=");
            log_dec(sb.marker);
            log_text(" groups=");
            log_dec(sb.groups);
            log_text(" rows=");
            log_dec(sb.count);
            log_text(" tsc=");
            log_dec(sb.tsc_best);
            log_text(" [");
            log_dec(sb.tsc_rep[0]);
            log_char(' ');
            log_dec(sb.tsc_rep[1]);
            log_char(' ');
            log_dec(sb.tsc_rep[2]);
            log_text("]");
            log_text(" bad=");
            log_dec(sb.bad);
            log_text(" first_bad=");
            log_dec(sb.first_bad_index);
            log_text("/0x");
            log_hex(sb.first_bad_got, 8);
            log_text("/0x");
            log_hex(sb.first_bad_want, 8);
            log_char('\n');
            if (iret != 0 || sb.marker == 0u || sb.bad != 0u)
                bench_fail = 1;
        }

        igfx_gen9_gpgpu_result_t gr;
        log_text("probe: gpgpu-start\n");
        int gpgpu_ret = igfx_gen9_gpgpu_run(&display,
            igfx_gen9_add1_simd32_kernel,
            (uint32_t)sizeof(igfx_gen9_add1_simd32_kernel), &gr);
        log_text("probe: gpgpu ret=");
        log_dec(gpgpu_ret < 0 ? (uint64_t)(-gpgpu_ret) : 0u);
        log_text(" pool_err=");
        log_dec(gr.pool_error < 0 ? (uint64_t)(-gr.pool_error) : 0u);
        log_text(" open_err=");
        log_dec(gr.open_error < 0 ? (uint64_t)(-gr.open_error) : 0u);
        log_text(" fw_gt=0x");
        log_hex(gr.fw_gt_ack, 8);
        log_text(" fw_rd=0x");
        log_hex(gr.fw_render_ack, 8);
        log_text(" rb=0x");
        log_hex(gr.rb_ctl, 2);
        log_char('/');
        log_hex(gr.rb_start, 8);
        log_char('/');
        log_hex(gr.rb_tail, 4);
        log_char('/');
        log_hex(gr.rb_head, 4);
        log_char('\n');
        log_text(" pool_page=0x");
        log_hex(gr.pool_first_page, 4);
        log_text(" pages=");
        log_dec(gr.pool_pages);
        log_text(" ring_phys=0x");
        log_hex(gr.ring_phys, 8);
        log_text(" saved=0x");
        log_hex(gr.saved_ctl, 8);
        log_char('/');
        log_hex(gr.saved_start, 8);
        log_char('/');
        log_hex(gr.saved_tail, 8);
        log_char('/');
        log_hex(gr.saved_head, 8);
        log_char('\n');
        log_text("probe: gpgpu scratch submit=");
        log_dec(gr.scratch_submit < 0 ? (uint64_t)(-gr.scratch_submit) : 0u);
        log_text(" head=0x");
        log_hex(gr.scratch_head, 8);
        log_text(" val=0x");
        log_hex(gr.scratch_val, 8);
        log_char('\n');
        log_text("probe: gpgpu pre submit=");
        log_dec(gr.pre_submit < 0 ? (uint64_t)(-gr.pre_submit) : 0u);
        log_text(" head=0x");
        log_hex(gr.pre_head, 8);
        log_text(" polls=");
        log_dec(gr.pre_polls);
        log_text(" marker=");
        log_dec(gr.pre_marker);
        log_text(" m2=0x");
        log_hex(gr.pre_m2, 8);
        log_char('\n');
        log_text("probe: gpgpu eot submit=");
        log_dec(gr.eot_submit < 0 ? (uint64_t)(-gr.eot_submit) : 0u);
        log_text(" head=0x");
        log_hex(gr.eot_head, 8);
        log_text(" polls=");
        log_dec(gr.eot_polls);
        log_text(" marker=");
        log_dec(gr.eot_marker);
        log_char('\n');
        log_text("probe: gpgpu s1 submit=");
        log_dec(gr.stage1_submit < 0 ? (uint64_t)(-gr.stage1_submit) : 0u);
        log_text(" head=0x");
        log_hex(gr.stage1_head, 8);
        log_text(" polls=");
        log_dec(gr.stage1_polls);
        log_text(" marker=");
        log_dec(gr.stage1_marker);
        log_text(" bad=");
        log_dec(gr.stage1_bad);
        log_text(" touched=");
        log_dec(gr.stage1_touched);
        log_char('\n');
        log_text("probe: gpgpu s2 submit=");
        log_dec(gr.stage2_submit < 0 ? (uint64_t)(-gr.stage2_submit) : 0u);
        log_text(" head=0x");
        log_hex(gr.stage2_head, 8);
        log_text(" polls=");
        log_dec(gr.stage2_polls);
        log_text(" marker=");
        log_dec(gr.stage2_marker);
        log_text(" bad=");
        log_dec(gr.stage2_bad);
        log_text(" first_bad=");
        log_dec(gr.first_bad_index);
        log_text(" got=0x");
        log_hex(gr.first_bad_got, 8);
        log_text(" want=0x");
        log_hex(gr.first_bad_want, 8);
        log_char('\n');
        log_text("probe: gpgpu dbg1 excc=0x");
        log_hex(gr.s1_excc, 8);
        log_text(" ipeir=0x");
        log_hex(gr.s1_ipeir, 8);
        log_text(" ipehr=0x");
        log_hex(gr.s1_ipehr, 8);
        log_text(" instps=0x");
        log_hex(gr.s1_instps, 8);
        log_text(" acthd=0x");
        log_hex(gr.s1_acthd, 8);
        log_text(" fadd=0x");
        log_hex(gr.s1_dmafadd, 8);
        log_text(" mode=0x");
        log_hex(gr.s1_mode, 8);
        log_text(" eir=0x");
        log_hex(gr.s1_eir, 8);
        log_text(" esr=0x");
        log_hex(gr.s1_esr, 8);
        log_text(" emr=0x");
        log_hex(gr.s1_emr, 8);
        log_text(" idone=0x");
        log_hex(gr.s1_instdone, 8);
        log_text(" bb=0x");
        log_hex(gr.s1_bbstate, 8);
        log_text(" thr=0x");
        log_hex(gr.s1_thr, 8);
        log_text("/0x");
        log_hex(gr.s1_thr_udw, 8);
        log_text(" fsm2=0x");
        log_hex(gr.s1_fefsm2, 8);
        log_char('\n');
        log_text("probe: gpgpu dbg2 excc=0x");
        log_hex(gr.end_excc, 8);
        log_text(" ipeir=0x");
        log_hex(gr.end_ipeir, 8);
        log_text(" ipehr=0x");
        log_hex(gr.end_ipehr, 8);
        log_text(" instps=0x");
        log_hex(gr.end_instps, 8);
        log_text(" acthd=0x");
        log_hex(gr.end_acthd, 8);
        log_text(" fadd=0x");
        log_hex(gr.end_dmafadd, 8);
        log_text(" mode=0x");
        log_hex(gr.end_mode, 8);
        log_text(" eir=0x");
        log_hex(gr.end_eir, 8);
        log_text(" esr=0x");
        log_hex(gr.end_esr, 8);
        log_text(" emr=0x");
        log_hex(gr.end_emr, 8);
        log_text(" idone=0x");
        log_hex(gr.end_instdone, 8);
        log_text(" bb=0x");
        log_hex(gr.end_bbstate, 8);
        log_char('\n');
        log_text("probe: gpgpu bad submit=");
        log_dec(gr.bad_submit < 0 ? (uint64_t)(-gr.bad_submit) : 0u);
        log_text(" head=0x");
        log_hex(gr.bad_head, 8);
        log_text(" excc=0x");
        log_hex(gr.bad_excc, 8);
        log_text(" eir=0x");
        log_hex(gr.bad_eir, 8);
        log_text(" esr=0x");
        log_hex(gr.bad_esr, 8);
        log_text(" mode=0x");
        log_hex(gr.bad_mode, 8);
        log_char('\n');
        probe_next("gpgpu");
        if (gpgpu_ret != 0)
            fail(600u + (uint64_t)(-gpgpu_ret));
        if (gr.eot_marker == 0u)
            fail(607u);
        int stage1_ok = gr.stage1_bad == 0u && gr.stage1_touched == 0u;
        uint32_t worst_bad = gr.stage2_bad;
        if (!stage1_ok && gr.stage1_bad > worst_bad)
            worst_bad = gr.stage1_bad;
        if (!stage1_ok || gr.stage2_bad != 0u)
            fail(620u + (worst_bad > 63u ? 63u : worst_bad));
        log_text("probe: gpgpu-ok\n");
        if (bench_fail)
            fail(630u);
    }
#endif
#ifdef IGFX_PROBE_MODESET_REPLAY
    probe_next("before-replay");
    dump_replay_regs("before", &display, pipe_state.port);
    int replay_ret = igfx_gen9_modeset_replay(&display);
    dump_replay_regs("after", &display, pipe_state.port);
    if (replay_ret != 0)
        fail(440 + (uint64_t)(-replay_ret));
    log_text("probe: modeset-replay-done\n");
    probe_next("replay-done");
#endif
#endif /* !IGFX_PROBE_MODESET_SEQUENCE */

#ifdef IGFX_PROBE_MODESET_EDID
    {
        uint8_t edid_raw[IGFX_GEN9_EDID_BLOCK_SIZE * 2u];
        uint32_t edid_len = 0u;
        uint8_t edid_pin = 0xffu;
        int edid_ret = -1;

        for (size_t i = 0; i < child_count; i++) {
            igfx_gen9_vbt_child_device_t child;
            if (igfx_gen9_vbt_child_device(&vbt, i, &child) == 0
                    && child.dvo_port == pipe_state.port) {
                edid_pin = child.ddc_pin;
                break;
            }
        }
        log_text("probe: edid vbt-port=");
        log_dec(pipe_state.port);
        log_text(" pin=");
        log_dec(edid_pin);
        log_char('\n');
        if (edid_pin != 0xffu)
            edid_ret = igfx_gen9_edid_read(&mmio, edid_pin,
                edid_raw, sizeof(edid_raw), &edid_len);
        if (edid_ret != 0) {
            log_text("probe: edid vbt-read ret=");
            log_dec((uint64_t)(edid_ret < 0 ? -edid_ret : edid_ret));
            log_char('\n');
            for (uint8_t pin = 1u; pin < 8u; pin++) {
                if (pin == edid_pin)
                    continue;
                edid_ret = igfx_gen9_edid_read(&mmio, pin,
                    edid_raw, sizeof(edid_raw), &edid_len);
                log_text("probe: edid scan pin=");
                log_dec(pin);
                log_text(" ret=");
                log_dec((uint64_t)(edid_ret < 0 ? -edid_ret : edid_ret));
                log_char('\n');
                if (edid_ret == 0) {
                    edid_pin = pin;
                    break;
                }
            }
        }
        if (edid_ret != 0)
            fail(560u + (uint64_t)(edid_ret < 0 ? -edid_ret : edid_ret));

        igfx_gen9_edid_info_t edid_info;
        int edid_parse = igfx_gen9_edid_parse(edid_raw, edid_len, &edid_info);
        if (edid_parse != 0)
            fail(580u + (uint64_t)(-edid_parse));

        log_text("probe: edid ok pin=");
        log_dec(edid_pin);
        log_text(" len=");
        log_dec(edid_len);
        log_text(" mfg=0x");
        log_hex(edid_info.manufacturer, 4);
        log_text(" product=0x");
        log_hex(edid_info.product_code, 4);
        log_text(" size=");
        log_dec(edid_info.width_cm);
        log_char('x');
        log_dec(edid_info.height_cm);
        log_text(" timings=");
        log_dec(edid_info.timing_count);
        log_text(" pref=");
        log_dec(edid_info.has_preferred);
        log_text(" range=");
        log_dec(edid_info.has_range_limits);
        if (edid_info.has_range_limits) {
            log_text(" v=");
            log_dec(edid_info.min_vrate_hz);
            log_char('-');
            log_dec(edid_info.max_vrate_hz);
            log_text(" h=");
            log_dec(edid_info.min_hrate_khz);
            log_char('-');
            log_dec(edid_info.max_hrate_khz);
            log_text(" pclk=");
            log_dec(edid_info.max_pixel_clock_khz);
        }
        log_char('\n');

        igfx_gen9_timing_t edid_preferred;
        if (igfx_gen9_edid_select_preferred(&edid_info, &edid_preferred) == 0) {
            log_text("probe: edid-preferred ");
            log_dec(edid_preferred.hdisplay);
            log_char('x');
            log_dec(edid_preferred.vdisplay);
            log_text(" px=");
            log_dec(edid_preferred.pixel_clock_khz);
            log_text(" hb=");
            log_dec(edid_preferred.hblank);
            log_text(" vb=");
            log_dec(edid_preferred.vblank);
            log_char('\n');
        }

        for (uint32_t i = 0; i < edid_info.timing_count; i++) {
            const igfx_gen9_timing_t *t = &edid_info.timings[i];
            log_text("probe: edid-timing ");
            log_dec(i);
            log_text(" px=");
            log_dec(t->pixel_clock_khz);
            log_text(" h=");
            log_dec(t->hdisplay);
            log_text(" hb=");
            log_dec(t->hblank);
            log_text(" hs=");
            log_dec(t->hsync_start);
            log_text(" hw=");
            log_dec(t->hsync_width);
            log_text(" v=");
            log_dec(t->vdisplay);
            log_text(" vb=");
            log_dec(t->vblank);
            log_text(" vs=");
            log_dec(t->vsync_start);
            log_text(" vw=");
            log_dec(t->vsync_width);
            log_text(" hp=");
            log_dec(t->hsync_polarity);
            log_text(" vp=");
            log_dec(t->vsync_polarity);
            log_char('\n');
        }

#ifdef IGFX_PROBE_MODESET_EDID_INTERACTIVE
        probe_mode_t modes[PROBE_MODE_MAX];
        uint32_t mode_count = probe_build_modes(&display, &edid_info,
            modes, PROBE_MODE_MAX);
        log_text("probe: interactive modes=");
        log_dec(mode_count);
        log_char('\n');
        for (uint32_t i = 0; i < mode_count; i++) {
            log_text("probe: interactive-mode ");
            log_dec(i);
            log_text(" ");
            log_dec(modes[i].width);
            log_char('x');
            log_dec(modes[i].height);
            log_text(" px=");
            log_dec(modes[i].timing.pixel_clock_khz);
            log_text(" r=");
            log_dec(modes[i].refresh);
            log_char('\n');
        }
        if (mode_count == 0u)
            fail(590);
        uint32_t index = 0u;
        log_text("probe: interactive keys=Up/Down q=quit\n");
        (void)probe_mode_apply(&display, &modes[index], index);
        for (;;) {
            log_text("probe: interactive-ready idx=");
            log_dec(index);
            log_char('\n');
            int key = probe_get_key();
            if (key == 3)
                break;
            if (key == 1)
                index = index == 0u ? mode_count - 1u : index - 1u;
            else if (key == 2)
                index = (index + 1u) % mode_count;
            (void)probe_mode_apply(&display, &modes[index], index);
        }
        log_text("probe: interactive-done\n");
#else
        igfx_gen9_timing_t edid_720;
        int edid_sel = igfx_gen9_edid_find_timing(&edid_info, 1280u, 720u,
            &edid_720);
        log_text("probe: edid-select 1280x720 ok=");
        log_dec(edid_sel == 0 ? 1u : 0u);
        if (edid_sel == 0) {
            log_text(" px=");
            log_dec(edid_720.pixel_clock_khz);
            log_text(" hb=");
            log_dec(edid_720.hblank);
            log_text(" vb=");
            log_dec(edid_720.vblank);
        }
        log_char('\n');
        if (edid_sel != 0)
            fail(590u + (uint64_t)(-edid_sel));

        uint32_t edid_w = 1280u;
        uint32_t edid_h = 720u;
        uint32_t edid_pitch = (edid_w * 4u + 63u) & ~63u;
        uint32_t edid_row_words = edid_pitch / 4u;
        volatile uint32_t *edid_base = (volatile uint32_t *)
            (display.fb.base + display.surface_b);
        for (uint32_t row = 0; row < edid_h; row++) {
            volatile uint32_t *line = edid_base
                + (uint64_t)row * edid_row_words;
            for (uint32_t col = 0; col < edid_w; col++)
                line[col] = UINT32_C(0x0000ff00);
        }

        int edid_mode = igfx_gen9_modeset_apply_mode(&display, &edid_720,
            edid_w, edid_h, display.surface_b);
        log_text("probe: edid-mode ret=");
        log_dec(edid_mode < 0 ? (uint64_t)(-edid_mode) : 0u);
        log_text(" cfgcr1=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c040u), 8);
        log_text(" cfgcr2=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c044u), 8);
        log_text(" dpll=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c060u), 8);
        log_char('\n');
        if (edid_mode != 0)
            fail(600u + (uint64_t)(-edid_mode));

        uint32_t edid_fi = 0u;
        uint64_t edid_fc = 0u;
        int edid_fok = probe_wait_frames(&mmio, 4u, &edid_fi, &edid_fc);
        log_text("probe: edid-frame ok=");
        log_dec(edid_fok == 0 ? 1u : 0u);
        log_text(" iters=");
        log_dec(edid_fi);
        log_text(" cycles=");
        log_dec(edid_fc);
        log_text(" pipestat=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70024u), 8);
        log_char('\n');

        igfx_gen9_pipe_state_t edid_state;
        if (igfx_gen9_modeset_read(&display, &edid_state) == 0) {
            log_text("probe: edid-read h=");
            log_dec(edid_state.timing.hdisplay);
            log_text(" v=");
            log_dec(edid_state.timing.vdisplay);
            log_text(" hb=");
            log_dec(edid_state.timing.hblank);
            log_text(" vb=");
            log_dec(edid_state.timing.vblank);
            log_text(" hp=");
            log_dec(edid_state.timing.hsync_polarity);
            log_text(" vp=");
            log_dec(edid_state.timing.vsync_polarity);
            log_char('\n');
        }
        probe_next("after-edid-720p");
        log_text("probe: modeset-edid-done\n");
#endif
    }
#endif

#ifdef IGFX_PROBE_FLIP_EVENTS
    {
        igfx_gen9_surface_pool_t pool;
        int pool_ret = igfx_gen9_surface_pool_init(&display, &pool);
        log_text("probe: flip-events pool ret=");
        log_dec(pool_ret < 0 ? (uint64_t)(-pool_ret) : 0u);
        log_text(" start=0x");
        log_hex(pool.start_page, 4);
        log_text(" end=0x");
        log_hex(pool.end_page, 4);
        log_char('\n');
        if (pool_ret != 0)
            fail(620u + (uint64_t)(-pool_ret));

        igfx_gen9_surface_t *surf_a = NULL;
        igfx_gen9_surface_t *surf_b = NULL;
        int alloc_a = igfx_gen9_surface_alloc(&display, &pool,
            display.width, display.height, &surf_a);
        int alloc_b = igfx_gen9_surface_alloc(&display, &pool,
            display.width, display.height, &surf_b);
        log_text("probe: flip-events alloc a=");
        log_dec(alloc_a < 0 ? (uint64_t)(-alloc_a) : 0u);
        if (surf_a) {
            log_text(" gtt=0x");
            log_hex(surf_a->gtt_offset, 8);
            log_text(" phys=0x");
            log_hex(surf_a->physical_base, 8);
            log_text(" pages=");
            log_dec(surf_a->page_count);
        }
        log_text(" b=");
        log_dec(alloc_b < 0 ? (uint64_t)(-alloc_b) : 0u);
        if (surf_b) {
            log_text(" gtt=0x");
            log_hex(surf_b->gtt_offset, 8);
            log_text(" phys=0x");
            log_hex(surf_b->physical_base, 8);
            log_text(" pages=");
            log_dec(surf_b->page_count);
        }
        log_char('\n');
        if (alloc_a != 0 || alloc_b != 0)
            fail(630u);

        igfx_gen9_surface_fill(&display, surf_a, UINT32_C(0x0000ff00));
        igfx_gen9_surface_fill(&display, surf_b, UINT32_C(0x000000ff));
        log_text("probe: flip-events filled a=green b=blue\n");
        log_text("probe: flip-events geom w=");
        log_dec(display.width);
        log_text(" h=");
        log_dec(display.height);
        log_text(" pitch=");
        log_dec(display.pitch);
        log_text(" plane_size=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70190u), 8);
        log_text(" pipe_src=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6001cu), 8);
        log_text(" stride=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70188u), 8);
        log_text(" gtt_a[0]=0x");
        log_hex(igfx_mmio_read32(&display.gtt,
            surf_a->page_start * 8u), 8);
        log_text(" gtt_b[0]=0x");
        log_hex(igfx_mmio_read32(&display.gtt,
            surf_b->page_start * 8u), 8);
        log_text(" gtt_b[last]=0x");
        log_hex(igfx_mmio_read32(&display.gtt,
            (surf_b->page_start + surf_b->page_count - 1u) * 8u), 8);
        log_char('\n');
        log_text("probe: flip-events sample a top=0x");
        log_hex(probe_surface_sample(&display, surf_a, 0u, 0u), 8);
        log_text(" mid=0x");
        log_hex(probe_surface_sample(&display, surf_a, 0u,
            surf_a->height / 2u), 8);
        log_text(" last=0x");
        log_hex(probe_surface_sample(&display, surf_a,
            surf_a->width - 1u, surf_a->height - 1u), 8);
        log_text(" b top=0x");
        log_hex(probe_surface_sample(&display, surf_b, 0u, 0u), 8);
        log_text(" mid=0x");
        log_hex(probe_surface_sample(&display, surf_b, 0u,
            surf_b->height / 2u), 8);
        log_text(" last=0x");
        log_hex(probe_surface_sample(&display, surf_b,
            surf_b->width - 1u, surf_b->height - 1u), 8);
        log_char('\n');

        uint32_t bad_a = UINT32_MAX;
        for (uint32_t row = 0; row < surf_a->height; row++) {
            if (probe_surface_sample(&display, surf_a,
                    surf_a->width - 1u, row) != UINT32_C(0x0000ff00)) {
                bad_a = row;
                break;
            }
        }
        uint32_t bad_b = UINT32_MAX;
        for (uint32_t row = 0; row < surf_b->height; row++) {
            if (probe_surface_sample(&display, surf_b,
                    surf_b->width - 1u, row) != UINT32_C(0x000000ff)) {
                bad_b = row;
                break;
            }
        }
        log_text("probe: flip-events scan a_bad=");
        if (bad_a == UINT32_MAX)
            log_text("none");
        else
            log_dec(bad_a);
        log_text(" b_bad=");
        if (bad_b == UINT32_MAX) {
            log_text("none");
        } else {
            log_dec(bad_b);
            log_text(" b_phys=0x");
            log_hex(surf_b->physical_base
                + (uint64_t)bad_b * surf_b->pitch
                + (uint64_t)(surf_b->width - 1u) * 4u, 8);
        }
        log_char('\n');

        volatile uint32_t *b_last = (volatile uint32_t *)
            (display.fb.base + surf_b->gtt_offset)
            + (uint64_t)(surf_b->height - 1u) * (surf_b->pitch / 4u)
            + (surf_b->width - 1u);
        uint32_t before = *b_last;
        *b_last = UINT32_C(0x11223344);
        uint32_t after = *b_last;
        *b_last = UINT32_C(0x000000ff);
        log_text("probe: flip-events write-test before=0x");
        log_hex(before, 8);
        log_text(" after=0x");
        log_hex(after, 8);
        log_char('\n');

        static const char *const flip_tags[6] = {
            "flip-event-0", "flip-event-1", "flip-event-2",
            "flip-event-3", "flip-event-4", "flip-event-5",
        };
        for (uint32_t i = 0; i < 6u; i++) {
            igfx_gen9_surface_t *target = (i & 1u) ? surf_b : surf_a;
            igfx_gen9_flip_request_t request = { 0 };
            int async_ret = igfx_gen9_display_flip_async(&display,
                target->gtt_offset, i + 1u, &request);
            if (async_ret != 0)
                fail(640u + (uint64_t)(-async_ret));
            igfx_gen9_flip_event_t event = { 0 };
            uint32_t spins = 0u;
            int poll_ret = 0;
            for (; spins < 1000000u; spins++) {
                poll_ret = igfx_gen9_display_flip_poll(&display,
                    &request, &event);
                if (poll_ret != 0)
                    break;
            }
            log_text("probe: flip-event idx=");
            log_dec(i);
            log_text(" seq=");
            log_dec(event.sequence);
            log_text(" surface=0x");
            log_hex(event.surface, 8);
            log_text(" poll=");
            log_dec(poll_ret);
            log_text(" spins=");
            log_dec(spins);
            log_text(" frame=");
            log_dec(event.frame_count);
            log_text(" flip=");
            log_dec(event.flip_count);
            log_text(" fd=");
            log_dec(event.frame_delta);
            log_text(" fld=");
            log_dec(event.flip_delta);
            log_text(" live=0x");
            log_hex(event.surflive, 8);
            log_char('\n');
            if (poll_ret != 1)
                fail(650u + (uint64_t)(poll_ret < 0 ? -poll_ret : 0));

            uint32_t vstart = igfx_gen9_display_vblank_count(&display);
            uint32_t vend = 0u;
            int vret = igfx_gen9_display_vblank_wait(&display, vstart,
                1000000u, &vend);
            log_text("probe: vblank-event start=");
            log_dec(vstart);
            log_text(" end=");
            log_dec(vend);
            log_text(" ret=");
            log_dec(vret < 0 ? (uint64_t)(-vret) : 0u);
            log_char('\n');
            if (vret != 0)
                fail(660u + (uint64_t)(-vret));
            probe_next(flip_tags[i]);
        }
        igfx_gen9_surface_release(surf_a);
        igfx_gen9_surface_release(surf_b);
        log_text("probe: flip-events done; released a/b\n");
    }
#endif

#ifdef IGFX_PROBE_MODESET_SEQUENCE
    {
        igfx_gen9_timing_t seq_timing[3];
        uint32_t seq_w[3] = { 1280u, 1024u, display.width };
        uint32_t seq_h[3] = { 720u, 768u, display.height };
        const char *seq_tags[3] = { "after-720p", "after-1024x768", "after-1080p" };

        seq_timing[0] = (igfx_gen9_timing_t){ 0 };
        seq_timing[0].pixel_clock_khz = 74250u;
        seq_timing[0].hdisplay = 1280u;
        seq_timing[0].hblank = 370u;
        seq_timing[0].hsync_start = 110u;
        seq_timing[0].hsync_width = 40u;
        seq_timing[0].vdisplay = 720u;
        seq_timing[0].vblank = 30u;
        seq_timing[0].vsync_start = 5u;
        seq_timing[0].vsync_width = 5u;

        seq_timing[1] = (igfx_gen9_timing_t){ 0 };
        seq_timing[1].pixel_clock_khz = 65000u;
        seq_timing[1].hdisplay = 1024u;
        seq_timing[1].hblank = 320u;
        seq_timing[1].hsync_start = 24u;
        seq_timing[1].hsync_width = 136u;
        seq_timing[1].vdisplay = 768u;
        seq_timing[1].vblank = 38u;
        seq_timing[1].vsync_start = 3u;
        seq_timing[1].vsync_width = 6u;
        seq_timing[1].hsync_polarity = 2u;
        seq_timing[1].vsync_polarity = 2u;

        seq_timing[2] = pipe_state.timing;

        for (uint32_t i = 0; i < 3u; i++) {
            uint32_t pitch = (seq_w[i] * 4u + 63u) & ~63u;
            uint32_t row_words = pitch / 4u;
            volatile uint32_t *base = (volatile uint32_t *)
                (display.fb.base + display.surface_b);
            for (uint32_t row = 0; row < seq_h[i]; row++) {
                volatile uint32_t *line = base
                    + (uint64_t)row * row_words;
                for (uint32_t col = 0; col < seq_w[i]; col++)
                    line[col] = UINT32_C(0x0000ff00);
            }

            int ret = igfx_gen9_modeset_apply_mode(&display,
                &seq_timing[i], seq_w[i], seq_h[i], display.surface_b);
            log_text("probe: seq ");
            log_dec(i);
            log_text(" ");
            log_text(seq_tags[i]);
            log_text(" ret=");
            log_dec(ret < 0 ? (uint64_t)(-ret) : 0u);
            log_text(" cfgcr1=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x6c040u), 8);
            log_text(" cfgcr2=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x6c044u), 8);
            log_text(" dpll=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x6c060u), 8);
            log_text(" wm_lt=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x45270u), 8);
            log_text(" wm=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x70240u), 8);
            log_text(" stride=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x70188u), 8);
            log_text(" pipestat=0x");
            log_hex(igfx_mmio_read32(&mmio, 0x70024u), 8);
            log_char('\n');
            if (ret != 0)
                fail(500u + i * 10u + (uint64_t)(-ret));

            uint32_t fi = 0u;
            uint64_t fc = 0u;
            int fok = probe_wait_frames(&mmio, 4u, &fi, &fc);
            log_text("probe: seq-frame ");
            log_dec(i);
            log_text(" ok=");
            log_dec(fok == 0 ? 1u : 0u);
            log_text(" iters=");
            log_dec(fi);
            log_text(" cycles=");
            log_dec(fc);
            log_char('\n');

            igfx_gen9_pipe_state_t st;
            if (igfx_gen9_modeset_read(&display, &st) == 0) {
                log_text("probe: seq-read ");
                log_dec(i);
                log_text(" h=");
                log_dec(st.timing.hdisplay);
                log_text(" v=");
                log_dec(st.timing.vdisplay);
                log_text(" hb=");
                log_dec(st.timing.hblank);
                log_text(" vb=");
                log_dec(st.timing.vblank);
                log_text(" hp=");
                log_dec(st.timing.hsync_polarity);
                log_text(" vp=");
                log_dec(st.timing.vsync_polarity);
                log_char('\n');
            }
            probe_next(seq_tags[i]);
        }
        log_text("probe: modeset-sequence-done\n");
    }
#endif
#if defined(IGFX_PROBE_MODESET_CHANGE) && !defined(IGFX_PROBE_MODESET_SEQUENCE) && !defined(IGFX_PROBE_MODESET_EDID)
    probe_next("before-mode-change");
    {
        uint32_t change_w;
        uint32_t change_h;
        igfx_gen9_timing_t change_timing = { 0 };
        int want_720 = display.width >= 1280u && display.height >= 720u
                && display.pitch >= 1280u * 4u;
#ifdef IGFX_PROBE_MODESET_CHANGE_1024
        want_720 = 0;
#endif
        if (want_720) {
            change_w = 1280u;
            change_h = 720u;
            change_timing.pixel_clock_khz = 74250u;
            change_timing.hdisplay = 1280u;
            change_timing.hblank = 370u;
            change_timing.hsync_start = 110u;
            change_timing.hsync_width = 40u;
            change_timing.vdisplay = 720u;
            change_timing.vblank = 30u;
            change_timing.vsync_start = 5u;
            change_timing.vsync_width = 5u;
        } else {
            change_w = 1024u;
            change_h = 768u;
            change_timing.pixel_clock_khz = 65000u;
            change_timing.hdisplay = 1024u;
            change_timing.hblank = 320u;
            change_timing.hsync_start = 24u;
            change_timing.hsync_width = 136u;
            change_timing.vdisplay = 768u;
            change_timing.vblank = 38u;
            change_timing.vsync_start = 3u;
            change_timing.vsync_width = 6u;
            change_timing.hsync_polarity = 2u;
            change_timing.vsync_polarity = 2u;
        }
        uint32_t change_pitch = (change_w * 4u + 63u) & ~63u;
        volatile uint32_t *change_base =
            (volatile uint32_t *)(display.fb.base + display.surface_b);
        uint32_t change_row_words = change_pitch / 4u;
        for (uint32_t row = 0; row < change_h; row++) {
            volatile uint32_t *line = change_base
                + (uint64_t)row * change_row_words;
            for (uint32_t col = 0; col < change_w; col++)
                line[col] = UINT32_C(0x0000ff00);
        }
        uint32_t pre_frame_iters = 0u;
        uint64_t pre_frame_cycles = 0u;
        int pre_frame_ok = probe_wait_frames(&mmio, 4u, &pre_frame_iters,
            &pre_frame_cycles);
        log_text("probe: change-aux before target=");
        log_dec(change_w);
        log_char('x');
        log_dec(change_h);
        log_text(" dpll_ddi_b=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x46014u), 8);
        log_text(" dpll_ctrl2=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c05cu), 8);
        log_text(" trans_clk=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x46140u), 8);
        log_text(" wm_lt=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x45270u), 8);
        log_text(" wm=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70240u), 8);
        log_text(" ps=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x68180u), 8);
        log_text(" pipestat=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70024u), 8);
        log_text(" trans_sel=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c00cu), 8);
        log_text(" ps_coeff=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x68170u), 8);
        log_text(" ps_win=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x68174u), 8);
        log_text(" frame_ok=");
        log_dec(pre_frame_ok == 0 ? 1u : 0u);
        log_text(" frame_iters=");
        log_dec(pre_frame_iters);
        log_text(" frame_cycles=");
        log_dec(pre_frame_cycles);
        log_char('\n');
        igfx_mmio_write32(&mmio, 0x70024u, 0x80000000u); /* W1C FIFO underrun */
        int change_ret = igfx_gen9_modeset_apply_mode(&display,
            &change_timing, change_w, change_h, display.surface_b);
        log_text("probe: mode-change ret=");
        log_dec(change_ret < 0 ? (uint64_t)(-change_ret) : 0u);
        log_text(" cfgcr1=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c040u), 8);
        log_text(" cfgcr2=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c044u), 8);
        log_text(" dpll=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c060u), 8);
        log_char('\n');
        if (change_ret != 0)
            fail(480 + (uint64_t)(-change_ret));
        log_text("probe: change-aux after dpll_ddi_b=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x46014u), 8);
        log_text(" dpll_ctrl2=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x6c05cu), 8);
        log_text(" trans_clk=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x46140u), 8);
        log_text(" wm_lt=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x45270u), 8);
        log_text(" wm=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70240u), 8);
        log_text(" ps=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x68180u), 8);
        uint32_t post_frame_iters = 0u;
        uint64_t post_frame_cycles = 0u;
        int post_frame_ok = probe_wait_frames(&mmio, 4u, &post_frame_iters,
            &post_frame_cycles);
        log_text(" frame_ok=");
        log_dec(post_frame_ok == 0 ? 1u : 0u);
        log_text(" frame_iters=");
        log_dec(post_frame_iters);
        log_text(" frame_cycles=");
        log_dec(post_frame_cycles);
        log_text(" pipestat=0x");
        log_hex(igfx_mmio_read32(&mmio, 0x70024u), 8);
        log_char('\n');
        dump_replay_regs("change", &display, pipe_state.port);
        igfx_gen9_pipe_state_t change_state;
        if (igfx_gen9_modeset_read(&display, &change_state) == 0) {
            log_text("probe: mode-change read h=");
            log_dec(change_state.timing.hdisplay);
            log_text(" v=");
            log_dec(change_state.timing.vdisplay);
            log_text(" hb=");
            log_dec(change_state.timing.hblank);
            log_text(" vb=");
            log_dec(change_state.timing.vblank);
            log_text(" hp=");
            log_dec(change_state.timing.hsync_polarity);
            log_text(" vp=");
            log_dec(change_state.timing.vsync_polarity);
            log_char('\n');
        }
    }
    log_text("probe: modeset-change-done\n");
    probe_next("mode-change-done");
#endif
    process_exit(0);
}
