/* ones 原生 Intel iGPU probe：PCI 配置、OpRegion、VBT 和 firmware plane A 接管。
 *
 * 当前不依赖 GOP framebuffer：通过 BAR0 读显示寄存器、通过 BAR2/GTT 写显存，
 * 验证双 surface flip 和自写 GTT 表项；自主 modeset/PLL/DDI 尚未实现。 */
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/runtime.h>

#include "igfx_display.h"
#include "igfx_mmio.h"
#include "igfx_opregion.h"
#include "igfx_pci.h"
#include "igfx_vbt.h"
#include "serial.h"

#define ECAM_VA UINT64_C(0x40000000)
#define ECAM_BUSES 4u
#define ECAM_MAP_BYTES (UINT64_C(0x100000) * ECAM_BUSES)
#define COM1_PORT UINT16_C(0x3f8)
#define COM2_PORT UINT16_C(0x2f8)

/* 真机只接了 COM1（0x3f8）；QEMU 验收习惯看 COM2（0x2f8）。同时写两份，
 * 两个口都拿不到才算日志通道失败。 */
static ones_serial_t g_log_com1 = { .grant = -1, .space = -1 };
static ones_serial_t g_log_com2 = { .grant = -1, .space = -1 };

static long invoke(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
        uint64_t a3, uint64_t a4, uint64_t a5)
{
    return zero_syscall6(number, a0, a1, a2, a3, a4, a5);
}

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
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE,
        (uint64_t)grant, offset, 1, value, 0, 0);
}

static long pio_read_byte(long grant, uint64_t offset)
{
    return invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_READ,
        (uint64_t)grant, offset, 1, 0, 0, 0);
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
    long grant = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
        (uint64_t)pio_space, (uint64_t)&request, 0, 0, 0, 0);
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
    long pio_space = invoke(ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO, 0, 0, 0, 0, 0);
    if (pio_space < 0)
        return -1;
    if (open_serial_port(pio_space, COM1_PORT, 1, &g_log_com1) < 0)
        g_log_com1.grant = -1;
    if (open_serial_port(pio_space, COM2_PORT, 0, &g_log_com2) < 0)
        g_log_com2.grant = -1;
    return (g_log_com1.grant < 0 && g_log_com2.grant < 0) ? -1 : 0;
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
                + (uint64_t)d * (IGFX_PCI_ECAM_DEVICE_BYTES / 4u)
                + (uint64_t)f * (IGFX_PCI_ECAM_FUNCTION_BYTES / 4u);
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
    igfx_pci_device_t gpu;
    if (igfx_pci_find_display(ecam, 0, &gpu) != 0) {
        (void)zero_experimental_pci_window_unmap(window, ECAM_VA,
            ECAM_MAP_BYTES);
        fail(106);
    }
    if (zero_experimental_pci_window_unmap(window, ECAM_VA, ECAM_MAP_BYTES)
            != 0)
        fail(107);
    if (invoke(SYSCALL_CAP_CLOSE, window, 0, 0, 0, 0, 0))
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
    log_char('\n');

    igfx_display_t display;
    int display_ret = igfx_display_open(&gpu, &display);
    if (display_ret != 0)
        fail(400 + (uint64_t)(-display_ret));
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

    igfx_opregion_t opregion;
    int opret = igfx_opregion_open(fw->handle, fw->region_count, gpu.asls,
        &opregion);
    if (opret != 0)
        fail(200 + (uint64_t)(-opret));

    log_text("probe: opregion src=");
    log_text(opregion.source == IGFX_OPREGION_SOURCE_FWMW ? "fwmw" : "mmio");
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

    igfx_vbt_t vbt;
    int vbtret = igfx_vbt_parse(opregion.vbt, opregion.vbt_length, &vbt);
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
    if (igfx_vbt_for_each_block(&vbt, log_vbt_block, &block_count) != 0)
        fail(310);
    log_text("probe: blocks=");
    log_dec(block_count);
    log_char('\n');

    size_t child_count = igfx_vbt_child_device_count(&vbt);
    log_text("probe: child_devices=");
    log_dec((uint64_t)child_count);
    log_char('\n');
    for (size_t i = 0; i < child_count; i++) {
        igfx_vbt_child_device_t child;
        if (igfx_vbt_child_device(&vbt, i, &child) != 0)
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
    igfx_display_fill(&display, display.surface_a, UINT32_C(0x0000ff00));
    static const uint32_t bars[8] = {
        0x00ffffffu, 0x0000ffffu, 0x00ff00ffu, 0x00ff0000u,
        0x000000ffu, 0x0000ff00u, 0x00ffff00u, 0x00000000u,
    };
    for (uint32_t i = 0; i < 8u; i++) {
        uint32_t x0 = (fb_width * i) / 8u;
        uint32_t x1 = (fb_width * (i + 1u)) / 8u;
        igfx_display_fill_rect(&display, display.surface_b, x0, 0u,
            x1 - x0, fb_height, bars[i]);
    }
    igfx_display_program_plane(&display, display.surface_b);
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
    log_hex(igfx_display_surflive(&display), 8);
    log_char('\n');
    log_text("probe: db write A=0x");
    log_hex(igfx_mmio_read32(&fb, 0), 8);
    log_text(" B=0x");
    log_hex(igfx_mmio_read32(&fb, (uint32_t)surf_b), 8);
    log_char('\n');
    uint32_t surf_b32 = (uint32_t)surf_b;
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t target = (i & 1u) ? surf_b32 : 0u;
        igfx_display_flip(&display, target);
        for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
            __asm__ volatile("");
        log_text("probe: db flip ");
        log_dec(i);
        log_text(" surf=0x");
        log_hex(target, 8);
        log_text(" live=0x");
        log_hex(igfx_display_surflive(&display), 8);
        log_char('\n');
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
    igfx_display_flip(&display, alias_surf);
    for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
        __asm__ volatile("");
    log_text("probe: gtt alias live=0x");
    log_hex(igfx_display_surflive(&display), 8);
    log_char('\n');
    igfx_display_flip(&display, display.surface_b);
    for (volatile uint32_t spin = 0; spin < 30000000u; spin++)
        __asm__ volatile("");
    log_text("probe: final surf=0x");
    log_hex(display.surface_b, 8);
    log_text(" live=0x");
    log_hex(igfx_display_surflive(&display), 8);
    log_char('\n');
    log_text("probe: gtt-alias-done\n");
    process_exit(0);
}
