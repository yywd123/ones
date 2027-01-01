#include "igfx_mmio.h"

#include <stddef.h>
#include <zero/abi.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/resource_grant_syscall.h>
#include <zero/runtime.h>

#define IGFX_PAGE_SIZE UINT64_C(4096)

static int add_overflow_u64(uint64_t left, uint64_t right, uint64_t *out)
{
    if (left > UINT64_MAX - right)
        return 1;
    *out = left + right;
    return 0;
}

long igfx_mmio_root_open(void)
{
    return zero_experimental_resource_grant_root_open(
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO);
}

int igfx_mmio_map(long space, uint64_t physical, uint64_t length,
        uintptr_t target_va, uint64_t protections, igfx_mmio_t *out)
{
    if (space < 0 || !out || !length || !protections
            || (physical & (IGFX_PAGE_SIZE - 1)) != 0
            || (length & (IGFX_PAGE_SIZE - 1)) != 0
            || (target_va & (IGFX_PAGE_SIZE - 1)) != 0)
        return -1;
    uint64_t end = 0;
    if (add_overflow_u64(physical, length, &end) != 0)
        return -1;
    (void)end;

    zero_experimental_resource_grant_create_request_t create = {
        .size = sizeof(create),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO,
        .base = physical,
        .length = length,
        .rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK,
    };
    long grant = zero_experimental_resource_grant_create(
        (uint64_t)space, &create);
    if (grant < 0)
        return -2;

    zero_experimental_resource_grant_mmio_map_request_t map = {
        .size = sizeof(map),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .flags = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_MAP_FIXED_NOREPLACE,
        .offset = 0,
        .length = length,
        .target_virtual_address = target_va,
        .protections = protections,
    };
    long mapped = zero_experimental_resource_grant_mmio_map(grant, &map);
    if (mapped != 0) {
        (void)zero_cap_close((uint64_t)grant);
        return -3;
    }

    *out = (igfx_mmio_t) {
        .base = (volatile uint8_t *)(uintptr_t)target_va,
        .length = length,
        .space = space,
        .grant = grant,
    };
    return 0;
}

int igfx_mmio_open(uint64_t physical, uint64_t length, uintptr_t target_va,
        uint64_t protections, igfx_mmio_t *out)
{
    long space = igfx_mmio_root_open();
    if (space < 0)
        return -4;
    int result = igfx_mmio_map(space, physical, length, target_va,
        protections, out);
    if (result != 0)
        (void)zero_cap_close((uint64_t)space);
    return result;
}
