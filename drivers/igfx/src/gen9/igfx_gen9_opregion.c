#include "igfx_gen9_opregion.h"

#include <zero/abi.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/runtime.h>

#define IGFX_PAGE_SIZE 4096u
#define IGFX_GEN9_OPREGION_VA UINT64_C(0x50000000)
#define IGFX_GEN9_OPREGION_EXT_VA UINT64_C(0x52000000)
#define IGFX_GEN9_OPREGION_MAX_VBT (64u * 1024u)
#define IGFX_GEN9_OPREGION_MAX_REGIONS 64u

typedef struct mapped_range {
    uintptr_t va;
    uint64_t physical;
    uint64_t length;
    int source;
    long space;
    long grant;
} mapped_range_t;

static uint16_t read16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read64(const uint8_t *p)
{
    return (uint64_t)read32(p) | ((uint64_t)read32(p + 4) << 32);
}

static int bytes_equal(const uint8_t *left, const char *right, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (left[i] != (uint8_t)right[i])
            return 0;
    return 1;
}

static int add_overflow_u64(uint64_t left, uint64_t right, uint64_t *out)
{
    if (left > UINT64_MAX - right)
        return 1;
    *out = left + right;
    return 0;
}

static int map_firmware_window(uint64_t fw_handle, uint32_t fw_region_count,
        uint64_t physical, uint64_t length, uintptr_t target_va,
        mapped_range_t *out)
{
    if (!fw_handle || !fw_region_count)
        return -1;
    uint32_t limit = fw_region_count;
    if (limit > IGFX_GEN9_OPREGION_MAX_REGIONS)
        limit = IGFX_GEN9_OPREGION_MAX_REGIONS;

    for (uint32_t index = 0; index < limit; index++) {
        zero_experimental_firmware_window_region_record_t record;
        if (zero_experimental_firmware_window_describe(fw_handle, index,
                &record) != (int64_t)sizeof(record))
            return -2;
        if (record.bytes == 0 || physical < record.physical_start)
            continue;
        uint64_t offset = physical - record.physical_start;
        if (offset >= record.bytes || length > record.bytes - offset)
            continue;
        if (zero_experimental_firmware_window_map(fw_handle, index, offset,
                length, target_va) != 0)
            return -3;
        *out = (mapped_range_t) {
            .va = (uintptr_t)target_va,
            .physical = physical,
            .length = length,
            .source = IGFX_GEN9_OPREGION_SOURCE_FWMW,
            .space = -1,
            .grant = -1,
        };
        return 0;
    }
    return -4;
}

static int map_mmio_grant(uint64_t physical, uint64_t length,
        uintptr_t target_va, mapped_range_t *out)
{
    long space = zero_syscall6(
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_ROOT_OPEN,
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO, 0, 0, 0, 0, 0);
    if (space < 0)
        return -1;

    zero_experimental_resource_grant_create_request_t create = {
        .size = sizeof(create),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO,
        .base = physical,
        .length = length,
        .rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK,
    };
    long grant = zero_syscall6(
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_CREATE,
        (uint64_t)space, (uint64_t)&create, 0, 0, 0, 0);
    if (grant < 0) {
        (void)zero_syscall6(SYSCALL_CAP_CLOSE, (uint64_t)space,
            0, 0, 0, 0, 0);
        return -2;
    }

    zero_experimental_resource_grant_mmio_map_request_t map = {
        .size = sizeof(map),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .flags = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_MAP_FIXED_NOREPLACE,
        .offset = 0,
        .length = length,
        .target_virtual_address = target_va,
        .protections = ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ,
    };
    long mapped = zero_syscall6(
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_SYSCALL_MMIO_MAP,
        (uint64_t)grant, (uint64_t)&map, 0, 0, 0, 0);
    if (mapped != 0) {
        (void)zero_syscall6(SYSCALL_CAP_CLOSE, (uint64_t)grant,
            0, 0, 0, 0, 0);
        (void)zero_syscall6(SYSCALL_CAP_CLOSE, (uint64_t)space,
            0, 0, 0, 0, 0);
        return -3;
    }

    *out = (mapped_range_t) {
        .va = (uintptr_t)target_va,
        .physical = physical,
        .length = length,
        .source = IGFX_GEN9_OPREGION_SOURCE_MMIO,
        .space = space,
        .grant = grant,
    };
    return 0;
}

static int map_range(uint64_t fw_handle, uint32_t fw_region_count,
        uint64_t physical, uint64_t length, uintptr_t target_va,
        mapped_range_t *out)
{
    uint64_t page = physical & ~(uint64_t)(IGFX_PAGE_SIZE - 1);
    uint64_t skip = physical - page;
    uint64_t total = 0;
    if (add_overflow_u64(skip, length, &total) != 0)
        return -1;
    total = (total + IGFX_PAGE_SIZE - 1)
        & ~(uint64_t)(IGFX_PAGE_SIZE - 1);
    if (total == 0)
        return -1;
    uint64_t end = 0;
    if (add_overflow_u64(page, total, &end) != 0)
        return -1;
    (void)end;

    if (map_firmware_window(fw_handle, fw_region_count, page, total,
            target_va, out) == 0)
        return 0;
    return map_mmio_grant(page, total, target_va, out);
}

int igfx_gen9_opregion_open(uint64_t fw_handle, uint32_t fw_region_count,
        uint64_t asls, igfx_gen9_opregion_t *out)
{
    if (!out || asls == 0)
        return -1;

    mapped_range_t primary;
    int mapped = map_range(fw_handle, fw_region_count, asls,
            IGFX_GEN9_OPREGION_MIN_BYTES, IGFX_GEN9_OPREGION_VA, &primary);
    if (mapped != 0)
        return -10 + mapped;

    uint64_t skip = asls - primary.physical;
    const uint8_t *base = (const uint8_t *)(primary.va + skip);
    if (!bytes_equal(base, IGFX_GEN9_OPREGION_SIGNATURE,
            sizeof(IGFX_GEN9_OPREGION_SIGNATURE) - 1))
        return -2;

    uint32_t size_kb = read32(base + IGFX_GEN9_OPREGION_SIZE_OFFSET);
    uint16_t version = read16(base + IGFX_GEN9_OPREGION_VERSION_OFFSET);
    uint32_t mboxes = read32(base + IGFX_GEN9_OPREGION_MBOXES_OFFSET);
    if (size_kb == 0)
        return -3;

    *out = (igfx_gen9_opregion_t) {
        .base = (uintptr_t)base,
        .size_kb = size_kb,
        .version = version,
        .mboxes = mboxes,
        .source = primary.source,
    };

    /* 先试 OpRegion 2.x 的扩展 VBT；成功才覆盖 mailbox 4。 */
    if (version >= 0x0200) {
        uint64_t rvda = read64(base + IGFX_GEN9_OPREGION_RVDA_OFFSET);
        uint32_t rvds = read32(base + IGFX_GEN9_OPREGION_RVDS_OFFSET);
        if (rvda && rvds && rvds <= IGFX_GEN9_OPREGION_MAX_VBT) {
            uint64_t vbt_phys = rvda;
            int ok = 1;
            if (version != 0x0200) {
                if (add_overflow_u64(asls, rvda, &vbt_phys) != 0)
                    ok = 0;
            }
            const uint8_t *vbt = NULL;
            if (ok && vbt_phys >= primary.physical
                    && vbt_phys - primary.physical < primary.length
                    && rvds <= primary.length
                        - (vbt_phys - primary.physical)) {
                vbt = (const uint8_t *)(primary.va
                    + (vbt_phys - primary.physical));
            } else if (ok) {
                mapped_range_t ext;
                if (map_range(fw_handle, fw_region_count, vbt_phys, rvds,
                        IGFX_GEN9_OPREGION_EXT_VA, &ext) == 0)
                    vbt = (const uint8_t *)(ext.va
                        + (vbt_phys - ext.physical));
            }
            if (vbt && bytes_equal(vbt, "$VBT", 4)) {
                out->vbt = vbt;
                out->vbt_length = rvds;
                out->vbt_extended = 1;
                return 0;
            }
        }
    }

    uint32_t max_vbt = (mboxes & IGFX_GEN9_OPREGION_MBOX_ASLE_EXT)
        ? 0x1c00u : IGFX_GEN9_OPREGION_MIN_BYTES;
    if (max_vbt > IGFX_GEN9_OPREGION_MIN_BYTES)
        max_vbt = IGFX_GEN9_OPREGION_MIN_BYTES;
    if (max_vbt <= IGFX_GEN9_OPREGION_VBT_OFFSET)
        return -4;
    const uint8_t *vbt = base + IGFX_GEN9_OPREGION_VBT_OFFSET;
    size_t vbt_length = max_vbt - IGFX_GEN9_OPREGION_VBT_OFFSET;
    if (!bytes_equal(vbt, "$VBT", 4))
        return -5;

    out->vbt = vbt;
    out->vbt_length = vbt_length;
    out->vbt_extended = 0;
    return 0;
}
