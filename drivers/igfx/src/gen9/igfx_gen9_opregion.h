#pragma once

#include <stddef.h>
#include <stdint.h>

#define IGFX_GEN9_OPREGION_SIGNATURE "IntelGraphicsMem"
#define IGFX_GEN9_OPREGION_MIN_BYTES 0x2000u
#define IGFX_GEN9_OPREGION_VBT_OFFSET 0x400u
#define IGFX_GEN9_OPREGION_VERSION_OFFSET 0x16u
#define IGFX_GEN9_OPREGION_SIZE_OFFSET 0x10u
#define IGFX_GEN9_OPREGION_MBOXES_OFFSET 0x58u
#define IGFX_GEN9_OPREGION_RVDA_OFFSET 0x3bau
#define IGFX_GEN9_OPREGION_RVDS_OFFSET 0x3c2u
#define IGFX_GEN9_OPREGION_MBOX_ASLE_EXT (1u << 4)

#define IGFX_GEN9_OPREGION_SOURCE_FWMW 1
#define IGFX_GEN9_OPREGION_SOURCE_MMIO 2

typedef struct igfx_gen9_opregion {
    uintptr_t base;
    uint32_t size_kb;
    uint16_t version;
    uint32_t mboxes;
    int source;
    const uint8_t *vbt;
    size_t vbt_length;
    int vbt_extended;
} igfx_gen9_opregion_t;

/* 映射并校验 OpRegion，定位 VBT（先 RVDA/RVDS，再 mailbox 4）。
 * 只建立只读映射；probe 结束后进程退出回收。 */
int igfx_gen9_opregion_open(uint64_t fw_handle, uint32_t fw_region_count,
        uint64_t asls, igfx_gen9_opregion_t *out);
