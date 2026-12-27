#include "igfx_gen9_edid.h"
#include "igfx_gen9_edid_tables.h"

#include <stddef.h>

#define IGFX_GEN9_MMIO_GMBUS0 0xc5100u
#define IGFX_GEN9_MMIO_GMBUS1 0xc5104u
#define IGFX_GEN9_MMIO_GMBUS2 0xc5108u
#define IGFX_GEN9_MMIO_GMBUS3 0xc510cu

#define IGFX_GEN9_GMBUS0_PIN_MASK 0x1fu
#define IGFX_GEN9_GMBUS1_READ_CMD 0x6e000001u
#define IGFX_GEN9_GMBUS2_INUSE (1u << 15)
#define IGFX_GEN9_GMBUS2_STALL (1u << 13)
#define IGFX_GEN9_GMBUS2_HW_RDY (1u << 11)
#define IGFX_GEN9_GMBUS2_NAK (1u << 10)
#define IGFX_GEN9_GMBUS2_ACTIVE (1u << 9)

#define IGFX_GEN9_EDID_I2C_ADDR 0xa0u
#define IGFX_GEN9_GMBUS_SPIN 200000u

static const uint8_t edid_header[8] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00
};

static int bytes_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int edid_block_checksum(const uint8_t *block)
{
    uint8_t sum = 0;
    for (uint32_t i = 0; i < IGFX_GEN9_EDID_BLOCK_SIZE; i++)
        sum = (uint8_t)(sum + block[i]);
    return sum == 0 ? 0 : -1;
}

static int gmbus_wait_clear(const igfx_mmio_t *mmio, uint32_t mask)
{
    for (uint32_t spin = 0; spin < IGFX_GEN9_GMBUS_SPIN; spin++)
        if ((igfx_mmio_read32(mmio, IGFX_GEN9_MMIO_GMBUS2) & mask) == 0u)
            return 0;
    return -1;
}

static int gmbus_wait_set(const igfx_mmio_t *mmio, uint32_t mask)
{
    for (uint32_t spin = 0; spin < IGFX_GEN9_GMBUS_SPIN; spin++)
        if ((igfx_mmio_read32(mmio, IGFX_GEN9_MMIO_GMBUS2) & mask) != 0u)
            return 0;
    return -1;
}

/* GMBUS INDEX 读：GMBUS1 的 [15:8] 是 EDID 字节偏移，[23:16] 是本次总字节数，
 * [7:0] 是 8-bit I2C 地址（bit0 置 1 表示读）。 */
static int gmbus_read_block(const igfx_mmio_t *mmio, uint8_t pin,
        uint8_t index, uint8_t *out, uint32_t length)
{
    if (!mmio || !out || length == 0u || length > 0x1ffu)
        return -1;

    if (gmbus_wait_clear(mmio, IGFX_GEN9_GMBUS2_INUSE) != 0)
        return -2;

    uint32_t gmbus0 = igfx_mmio_read32(mmio, IGFX_GEN9_MMIO_GMBUS0);
    gmbus0 = (gmbus0 & ~IGFX_GEN9_GMBUS0_PIN_MASK)
        | ((uint32_t)pin & IGFX_GEN9_GMBUS0_PIN_MASK);
    igfx_mmio_write32(mmio, IGFX_GEN9_MMIO_GMBUS0, gmbus0);

    if ((igfx_mmio_read32(mmio, IGFX_GEN9_MMIO_GMBUS2)
            & IGFX_GEN9_GMBUS2_NAK) != 0u) {
        igfx_mmio_write32(mmio, IGFX_GEN9_MMIO_GMBUS1, 0x80000000u);
        igfx_mmio_write32(mmio, IGFX_GEN9_MMIO_GMBUS1, 0u);
        if (gmbus_wait_clear(mmio, IGFX_GEN9_GMBUS2_ACTIVE) != 0)
            return -3;
    }

    uint32_t command = IGFX_GEN9_GMBUS1_READ_CMD
        | ((length & 0x1ffu) << 16)
        | ((uint32_t)index << 8)
        | IGFX_GEN9_EDID_I2C_ADDR | 1u;
    igfx_mmio_write32(mmio, IGFX_GEN9_MMIO_GMBUS1, command);

    uint32_t offset = 0;
    while (offset < length) {
        if (gmbus_wait_set(mmio, IGFX_GEN9_GMBUS2_HW_RDY) != 0)
            return -4;
        uint32_t status = igfx_mmio_read32(mmio, IGFX_GEN9_MMIO_GMBUS2);
        if ((status & IGFX_GEN9_GMBUS2_NAK) != 0u)
            return -5;
        if ((status & IGFX_GEN9_GMBUS2_STALL) != 0u)
            return -6;

        uint32_t dword = igfx_mmio_read32(mmio, IGFX_GEN9_MMIO_GMBUS3);
        for (uint32_t i = 0; i < 4u && offset < length; i++)
            out[offset++] = (uint8_t)((dword >> (8u * i)) & 0xffu);
    }

    if (gmbus_wait_clear(mmio, IGFX_GEN9_GMBUS2_ACTIVE) != 0)
        return -7;
    igfx_mmio_write32(mmio, IGFX_GEN9_MMIO_GMBUS0, 0u);
    igfx_mmio_write32(mmio, IGFX_GEN9_MMIO_GMBUS2, IGFX_GEN9_GMBUS2_INUSE);
    return 0;
}

int igfx_gen9_edid_read(const igfx_mmio_t *mmio, uint8_t pin,
        uint8_t *raw, uint32_t capacity, uint32_t *out_length)
{
    if (!mmio || !raw || !out_length
            || capacity < IGFX_GEN9_EDID_BLOCK_SIZE)
        return -1;

    int ret = gmbus_read_block(mmio, pin, 0u, raw,
        IGFX_GEN9_EDID_BLOCK_SIZE);
    if (ret != 0)
        return ret;
    if (!bytes_equal(raw, edid_header, sizeof(edid_header)))
        return 0x20;
    if (edid_block_checksum(raw) != 0)
        return 0x21;

    uint32_t blocks = 1u;
    if (raw[0x7e] != 0u) {
        if (capacity < IGFX_GEN9_EDID_BLOCK_SIZE * 2u)
            return -8;
        ret = gmbus_read_block(mmio, pin, 0x80u,
            raw + IGFX_GEN9_EDID_BLOCK_SIZE, IGFX_GEN9_EDID_BLOCK_SIZE);
        if (ret != 0)
            return ret;
        if (edid_block_checksum(raw + IGFX_GEN9_EDID_BLOCK_SIZE) != 0)
            return 0x22;
        blocks = 2u;
    }
    *out_length = blocks * IGFX_GEN9_EDID_BLOCK_SIZE;
    return 0;
}

static int parse_dtd(const uint8_t *d, igfx_gen9_timing_t *out)
{
    uint32_t clock10 = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (clock10 == 0u)
        return -1;

    uint32_t hactive = (uint32_t)d[2]
        | ((uint32_t)(d[4] & 0xf0u) << 4);
    uint32_t hblank = (uint32_t)d[3]
        | ((uint32_t)(d[4] & 0x0fu) << 8);
    uint32_t vactive = (uint32_t)d[5]
        | ((uint32_t)(d[7] & 0xf0u) << 4);
    uint32_t vblank = (uint32_t)d[6]
        | ((uint32_t)(d[7] & 0x0fu) << 8);
    uint32_t hfront = (uint32_t)d[8]
        | ((uint32_t)(d[11] & 0xc0u) << 2);
    uint32_t hsync = (uint32_t)d[9]
        | ((uint32_t)(d[11] & 0x30u) << 4);
    uint32_t vfront = (uint32_t)(d[10] >> 4)
        | ((uint32_t)(d[11] & 0x0cu) << 2);
    uint32_t vsync = (uint32_t)(d[10] & 0x0fu)
        | ((uint32_t)(d[11] & 0x03u) << 4);

    if (hactive < 2u || vactive < 2u || hblank == 0u || vblank == 0u)
        return -2;

    *out = (igfx_gen9_timing_t) {
        .pixel_clock_khz = clock10 * 10u,
        .hdisplay = hactive,
        .hblank = hblank,
        .hsync_start = hfront,
        .hsync_width = hsync,
        .vdisplay = vactive,
        .vblank = vblank,
        .vsync_start = vfront,
        .vsync_width = vsync,
        .interlace = (d[17] & 0x80u) != 0u ? 1u : 0u,
        /* DTD flags: bit1=H sync polarity, bit2=V sync polarity; 1 is positive.
         * igfx_gen9_timing_t uses 2 for inverted/negative. */
        .hsync_polarity = (d[17] & 0x02u) != 0u ? 0u : 2u,
        .vsync_polarity = (d[17] & 0x04u) != 0u ? 0u : 2u,
    };
    return 0;
}

static int timing_equal(const igfx_gen9_timing_t *a, const igfx_gen9_timing_t *b)
{
    return a->pixel_clock_khz == b->pixel_clock_khz
        && a->hdisplay == b->hdisplay && a->hblank == b->hblank
        && a->hsync_start == b->hsync_start
        && a->hsync_width == b->hsync_width
        && a->vdisplay == b->vdisplay && a->vblank == b->vblank
        && a->vsync_start == b->vsync_start
        && a->vsync_width == b->vsync_width
        && a->interlace == b->interlace
        && a->hsync_polarity == b->hsync_polarity
        && a->vsync_polarity == b->vsync_polarity;
}

static uint32_t timing_refresh_hz(const igfx_gen9_timing_t *t)
{
    uint64_t htotal = (uint64_t)t->hdisplay + t->hblank;
    uint64_t vtotal = (uint64_t)t->vdisplay + t->vblank;
    if (t->interlace)
        vtotal *= 2u;
    uint64_t pixels = htotal * vtotal;
    if (pixels == 0u)
        return 0u;
    uint64_t numerator = (uint64_t)t->pixel_clock_khz * 1000u;
    return (uint32_t)((numerator + pixels / 2u) / pixels);
}

static int timing_allowed(const igfx_gen9_edid_info_t *info,
        const igfx_gen9_timing_t *t)
{
    if (!info->has_range_limits)
        return 1;
    if (info->max_pixel_clock_khz != 0u
            && t->pixel_clock_khz > info->max_pixel_clock_khz)
        return 0;
    uint32_t refresh = timing_refresh_hz(t);
    if (refresh < info->min_vrate_hz || refresh > info->max_vrate_hz)
        return 0;
    uint64_t htotal = (uint64_t)t->hdisplay + t->hblank;
    if (htotal == 0u)
        return 0;
    uint32_t hrate_khz = (uint32_t)((uint64_t)t->pixel_clock_khz / htotal);
    if (hrate_khz < info->min_hrate_khz
            || hrate_khz > info->max_hrate_khz)
        return 0;
    return 1;
}

static void add_timing(igfx_gen9_edid_info_t *out,
        const igfx_gen9_timing_t *timing)
{
    if (out->timing_count >= IGFX_GEN9_EDID_MAX_TIMINGS)
        return;
    for (uint32_t i = 0; i < out->timing_count; i++)
        if (timing_equal(&out->timings[i], timing))
            return;
    out->timings[out->timing_count++] = *timing;
}

static const igfx_gen9_edid_mode_entry_t *find_dmt(uint8_t id)
{
    for (size_t i = 0; i < sizeof(igfx_gen9_edid_dmt_table)
            / sizeof(igfx_gen9_edid_dmt_table[0]); i++)
        if (igfx_gen9_edid_dmt_table[i].id == id)
            return &igfx_gen9_edid_dmt_table[i];
    return NULL;
}

static const igfx_gen9_edid_mode_entry_t *find_vic(uint8_t vic)
{
    for (size_t i = 0; i < sizeof(igfx_gen9_edid_vic_table)
            / sizeof(igfx_gen9_edid_vic_table[0]); i++)
        if (igfx_gen9_edid_vic_table[i].id == vic)
            return &igfx_gen9_edid_vic_table[i];
    return NULL;
}

static void parse_range_limits(const uint8_t *d, igfx_gen9_edid_info_t *out)
{
    if (d[3] != 0xfdu)
        return;
    out->has_range_limits = 1u;
    out->min_vrate_hz = d[5];
    out->max_vrate_hz = d[6];
    out->min_hrate_khz = d[7];
    out->max_hrate_khz = d[8];
    out->max_pixel_clock_khz = (uint32_t)d[9] * 10000u;
}

static void parse_established(const uint8_t *raw, igfx_gen9_edid_info_t *out)
{
    static const uint8_t established_dmt[24] = {
        0x00, 0x00, 0x04, 0x00, 0x05, 0x06, 0x08, 0x09,
        0x0a, 0x0b, 0x00, 0x0f, 0x10, 0x11, 0x12, 0x24,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    for (uint32_t bit = 0; bit < 24u; bit++) {
        uint8_t mask = (uint8_t)(1u << (7u - (bit % 8u)));
        if ((raw[0x23u + bit / 8u] & mask) == 0u)
            continue;
        uint8_t id = established_dmt[bit];
        if (id != 0u) {
            const igfx_gen9_edid_mode_entry_t *entry = find_dmt(id);
            if (entry)
                add_timing(out, &entry->timing);
            continue;
        }
        for (size_t i = 0; i < sizeof(igfx_gen9_edid_est_extra_table)
                / sizeof(igfx_gen9_edid_est_extra_table[0]); i++) {
            if (igfx_gen9_edid_est_extra_table[i].id == bit) {
                add_timing(out, &igfx_gen9_edid_est_extra_table[i].timing);
                break;
            }
        }
    }
}

static const igfx_gen9_edid_std_entry_t *find_std(uint16_t code)
{
    for (size_t i = 0; i < sizeof(igfx_gen9_edid_std_table)
            / sizeof(igfx_gen9_edid_std_table[0]); i++)
        if (igfx_gen9_edid_std_table[i].code == code)
            return &igfx_gen9_edid_std_table[i];
    return NULL;
}

static void parse_standard_timings(const uint8_t *raw,
        igfx_gen9_edid_info_t *out)
{
    for (uint32_t i = 0; i < 8u; i++) {
        const uint8_t *p = raw + 0x26u + i * 2u;
        uint8_t b0 = p[0];
        uint8_t b1 = p[1];
        if ((b0 == 0x01u && b1 == 0x01u) || b0 == 0u)
            continue;
        uint16_t code = (uint16_t)(((uint16_t)b0 << 8) | b1);
        const igfx_gen9_edid_std_entry_t *std = find_std(code);
        if (!std)
            continue;
        const igfx_gen9_edid_mode_entry_t *entry = find_dmt(std->dmt_id);
        if (entry)
            add_timing(out, &entry->timing);
    }
}

static void parse_cta_vdb(const uint8_t *block, uint32_t length,
        igfx_gen9_edid_info_t *out)
{
    for (uint32_t i = 0; i < length; i++) {
        uint8_t vic = (uint8_t)(block[i] & 0x7fu);
        if (vic == 0u)
            continue;
        const igfx_gen9_edid_mode_entry_t *entry = find_vic(vic);
        if (entry)
            add_timing(out, &entry->timing);
    }
}

int igfx_gen9_edid_parse(const uint8_t *raw, uint32_t length,
        igfx_gen9_edid_info_t *out)
{
    if (!raw || !out || length < IGFX_GEN9_EDID_BLOCK_SIZE)
        return -1;
    if (!bytes_equal(raw, edid_header, sizeof(edid_header)))
        return -2;
    if (edid_block_checksum(raw) != 0)
        return -3;

    uint32_t declared = (uint32_t)raw[0x7e] + 1u;
    uint32_t available = length / IGFX_GEN9_EDID_BLOCK_SIZE;
    if (declared < available)
        available = declared;
    if (available == 0u)
        available = 1u;

    *out = (igfx_gen9_edid_info_t) {
        .manufacturer = (uint16_t)(((uint16_t)raw[0x08] << 8) | raw[0x09]),
        .product_code = (uint16_t)(raw[0x0a] | ((uint16_t)raw[0x0b] << 8)),
        .width_cm = raw[0x15],
        .height_cm = raw[0x16],
        .block_count = (uint8_t)available,
    };

    for (uint32_t off = 0x36u; off + 18u <= IGFX_GEN9_EDID_BLOCK_SIZE;
            off += 18u) {
        const uint8_t *d = raw + off;
        if (d[0] == 0u && d[1] == 0u) {
            parse_range_limits(d, out);
            continue;
        }
        igfx_gen9_timing_t timing;
        if (parse_dtd(d, &timing) != 0)
            continue;
        if (!out->has_preferred) {
            out->has_preferred = 1u;
            out->preferred_index = (uint8_t)out->timing_count;
        }
        add_timing(out, &timing);
    }

    parse_established(raw, out);
    parse_standard_timings(raw, out);

    for (uint32_t block = 1u; block < available; block++) {
        const uint8_t *ext = raw + block * IGFX_GEN9_EDID_BLOCK_SIZE;
        if (edid_block_checksum(ext) != 0)
            return -4;
        if ((ext[0] & 0x03u) != 0x02u)
            continue; /* CTA-861 extension */
        uint32_t dtd_offset = ext[2];
        if (dtd_offset < 4u || dtd_offset > IGFX_GEN9_EDID_BLOCK_SIZE)
            dtd_offset = IGFX_GEN9_EDID_BLOCK_SIZE;

        for (uint32_t off = 4u; off < dtd_offset;) {
            uint8_t hdr = ext[off];
            uint32_t length = hdr & 0x1fu;
            uint32_t tag = hdr >> 5;
            if (off + 1u + length > dtd_offset)
                break;
            if (tag == 2u)
                parse_cta_vdb(ext + off + 1u, length, out);
            off += 1u + length;
        }

        if (dtd_offset >= IGFX_GEN9_EDID_BLOCK_SIZE)
            continue;
        for (uint32_t off = dtd_offset;
                off + 18u <= IGFX_GEN9_EDID_BLOCK_SIZE; off += 18u) {
            igfx_gen9_timing_t timing;
            if (parse_dtd(ext + off, &timing) == 0)
                add_timing(out, &timing);
        }
    }
    return 0;
}

int igfx_gen9_edid_select_preferred(const igfx_gen9_edid_info_t *info,
        igfx_gen9_timing_t *out)
{
    if (!info || !out)
        return -1;
    if (info->has_preferred
            && info->preferred_index < info->timing_count) {
        const igfx_gen9_timing_t *t = &info->timings[info->preferred_index];
        if (timing_allowed(info, t)) {
            *out = *t;
            return 0;
        }
    }
    int best = -1;
    uint64_t best_pixels = 0u;
    uint32_t best_refresh = 0u;
    for (uint32_t i = 0; i < info->timing_count; i++) {
        const igfx_gen9_timing_t *t = &info->timings[i];
        if (!timing_allowed(info, t))
            continue;
        uint64_t pixels = (uint64_t)t->hdisplay * t->vdisplay;
        uint32_t refresh = timing_refresh_hz(t);
        if (best < 0 || pixels > best_pixels
                || (pixels == best_pixels && refresh > best_refresh)) {
            best = (int)i;
            best_pixels = pixels;
            best_refresh = refresh;
        }
    }
    if (best >= 0) {
        *out = info->timings[best];
        return 0;
    }
    return -2;
}

int igfx_gen9_edid_find_timing(const igfx_gen9_edid_info_t *info,
        uint32_t hdisplay, uint32_t vdisplay,
        igfx_gen9_timing_t *out)
{
    if (!info || !out)
        return -1;
    if (hdisplay == 0u && vdisplay == 0u)
        return igfx_gen9_edid_select_preferred(info, out);

    int best = -1;
    uint32_t best_delta = UINT32_MAX;
    for (uint32_t i = 0; i < info->timing_count; i++) {
        const igfx_gen9_timing_t *t = &info->timings[i];
        if (t->hdisplay != hdisplay || t->vdisplay != vdisplay
                || !timing_allowed(info, t))
            continue;
        if (info->has_preferred && i == info->preferred_index) {
            *out = *t;
            return 0;
        }
        uint32_t refresh = timing_refresh_hz(t);
        uint32_t delta = refresh > 60u ? refresh - 60u : 60u - refresh;
        if (delta < best_delta) {
            best_delta = delta;
            best = (int)i;
        }
    }
    if (best >= 0) {
        *out = info->timings[best];
        return 0;
    }
    return -2;
}
