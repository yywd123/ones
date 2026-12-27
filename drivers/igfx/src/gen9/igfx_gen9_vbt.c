#include "igfx_gen9_vbt.h"

#define IGFX_GEN9_VBT_HEADER_MIN 32u
#define IGFX_GEN9_VBT_BDB_HEADER_MIN 22u
#define IGFX_GEN9_VBT_BLOCK_HEADER 3u
#define IGFX_GEN9_VBT_BLOCK_GAP 3u
#define IGFX_GEN9_VBT_CHILD_HEADER 5u
#define IGFX_GEN9_VBT_CHILD_MIN_STRIDE 25u

static uint16_t read16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int bytes_equal(const uint8_t *left, const uint8_t *right, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (left[i] != right[i])
            return 0;
    return 1;
}

int igfx_gen9_vbt_parse(const uint8_t *data, size_t length, igfx_gen9_vbt_t *out)
{
    static const uint8_t vbt_magic[4] = {'$', 'V', 'B', 'T'};
    static const uint8_t bdb_magic[16] = "BIOS_DATA_BLOCK ";

    if (!data || !out || length < IGFX_GEN9_VBT_HEADER_MIN)
        return -1;
    if (!bytes_equal(data, vbt_magic, sizeof(vbt_magic)))
        return -2;

    uint16_t header_size = read16(data + 22);
    uint16_t vbt_size = read16(data + 24);
    uint32_t bdb_offset = read32(data + 28);

    if (header_size < IGFX_GEN9_VBT_HEADER_MIN || header_size > vbt_size
            || vbt_size > length)
        return -3;
    if (bdb_offset < header_size
            || bdb_offset > (uint32_t)vbt_size - IGFX_GEN9_VBT_BDB_HEADER_MIN)
        return -4;

    const uint8_t *bdb = data + bdb_offset;
    if (!bytes_equal(bdb, bdb_magic, sizeof(bdb_magic)))
        return -5;

    uint16_t bdb_header_size = read16(bdb + 18);
    uint16_t bdb_size = read16(bdb + 20);
    if (bdb_header_size < IGFX_GEN9_VBT_BDB_HEADER_MIN
            || bdb_size < bdb_header_size
            || (uint64_t)bdb_offset + bdb_size > vbt_size)
        return -6;

    *out = (igfx_gen9_vbt_t) {
        .data = data,
        .length = length,
        .version = read16(data + 20),
        .header_size = header_size,
        .vbt_size = vbt_size,
        .bdb_offset = bdb_offset,
        .bdb_version = read16(bdb + 16),
        .bdb_header_size = bdb_header_size,
        .bdb_size = bdb_size,
    };
    (void)out->data;
    return 0;
}

int igfx_gen9_vbt_for_each_block(const igfx_gen9_vbt_t *vbt,
        igfx_gen9_vbt_block_visitor_t visitor, void *context)
{
    if (!vbt || !vbt->data || !visitor)
        return -1;
    const uint8_t *bdb = vbt->data + vbt->bdb_offset;
    size_t limit = vbt->bdb_size;
    size_t pos = vbt->bdb_header_size;

    while (pos + IGFX_GEN9_VBT_BLOCK_HEADER <= limit) {
        const uint8_t *block = bdb + pos;
        uint8_t id = block[0];
        /* The 16-bit field is the block size including the 3-byte header
         * for normal blocks; a few legacy blocks encode values < 3 and the
         * walker advances by field + 3 either way. */
        uint16_t block_size = read16(block + 1);
        if (block_size > limit - pos)
            return -2;
        uint16_t data_size = block_size > IGFX_GEN9_VBT_BLOCK_HEADER
            ? (uint16_t)(block_size - IGFX_GEN9_VBT_BLOCK_HEADER) : 0;
        if ((size_t)data_size + IGFX_GEN9_VBT_BLOCK_HEADER > limit - pos)
            return -2;

        int result = visitor(context, id, block + IGFX_GEN9_VBT_BLOCK_HEADER,
                data_size);
        if (result != 0)
            return result;

        size_t next = pos + block_size + IGFX_GEN9_VBT_BLOCK_GAP;
        if (next > limit)
            break;
        pos = next;
    }
    return 0;
}

typedef struct find_block_context {
    uint8_t target;
    const uint8_t *data;
    uint16_t size;
} find_block_context_t;

static int find_block_visitor(void *opaque, uint8_t id, const uint8_t *data,
        uint16_t size)
{
    find_block_context_t *context = opaque;
    if (id != context->target)
        return 0;
    context->data = data;
    context->size = size;
    return 1;
}

const uint8_t *igfx_gen9_vbt_find_block(const igfx_gen9_vbt_t *vbt, uint8_t id,
        uint16_t *out_size)
{
    find_block_context_t context = { .target = id };
    int result = igfx_gen9_vbt_for_each_block(vbt, find_block_visitor, &context);
    if (result != 1 || !context.data)
        return NULL;
    if (out_size)
        *out_size = context.size;
    return context.data;
}

size_t igfx_gen9_vbt_child_device_count(const igfx_gen9_vbt_t *vbt)
{
    uint16_t size = 0;
    const uint8_t *data = igfx_gen9_vbt_find_block(vbt,
            IGFX_GEN9_VBT_BLOCK_GENERAL_DEFINITIONS, &size);
    if (!data || size < IGFX_GEN9_VBT_CHILD_HEADER)
        return 0;
    uint8_t stride = data[4];
    if (stride < IGFX_GEN9_VBT_CHILD_MIN_STRIDE)
        return 0;
    return (size_t)(size - IGFX_GEN9_VBT_CHILD_HEADER) / stride;
}

int igfx_gen9_vbt_child_device(const igfx_gen9_vbt_t *vbt, size_t index,
        igfx_gen9_vbt_child_device_t *out)
{
    if (!vbt || !out)
        return -1;
    uint16_t size = 0;
    const uint8_t *data = igfx_gen9_vbt_find_block(vbt,
            IGFX_GEN9_VBT_BLOCK_GENERAL_DEFINITIONS, &size);
    if (!data || size < IGFX_GEN9_VBT_CHILD_HEADER)
        return -1;
    uint8_t stride = data[4];
    if (stride < IGFX_GEN9_VBT_CHILD_MIN_STRIDE)
        return -1;
    if (index >= (size_t)(size - IGFX_GEN9_VBT_CHILD_HEADER) / stride)
        return -1;

    const uint8_t *entry = data + IGFX_GEN9_VBT_CHILD_HEADER + index * stride;
    /* BDB v209 child_device_config 是 38 字节：dvo_cfg 在 22，
     * flags/support/aux 依次在 23/24/25。 */
    *out = (igfx_gen9_vbt_child_device_t) {
        .handle = read16(entry + 0),
        .device_type = read16(entry + 2),
        .dvo_port = entry[16],
        .ddc_pin = entry[19],
        .flags = entry[23],
        .support_flags = entry[24],
        .aux_channel = entry[25],
    };
    return 0;
}
