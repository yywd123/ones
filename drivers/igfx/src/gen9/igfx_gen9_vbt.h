#pragma once

#include <stddef.h>
#include <stdint.h>

/* Intel VBT 的最小只读视图。这里只冻结 probe 真正消费的块和字段形状，
 * 不复制完整 i915 VBT 字典。 */
#define IGFX_GEN9_VBT_BLOCK_GENERAL_DEFINITIONS 2u
#define IGFX_GEN9_VBT_BLOCK_DRIVER_FEATURES 7u
#define IGFX_GEN9_VBT_BLOCK_LFP_OPTIONS 10u

typedef struct igfx_gen9_vbt {
    const uint8_t *data;
    size_t length;
    uint16_t version;
    uint16_t header_size;
    uint16_t vbt_size;
    uint32_t bdb_offset;
    uint16_t bdb_version;
    uint16_t bdb_header_size;
    uint16_t bdb_size;
} igfx_gen9_vbt_t;

typedef struct igfx_gen9_vbt_child_device {
    uint16_t handle;
    uint16_t device_type;
    uint8_t dvo_port;
    uint8_t ddc_pin;
    uint8_t flags;
    uint8_t support_flags;
    uint8_t aux_channel;
} igfx_gen9_vbt_child_device_t;

typedef int (*igfx_gen9_vbt_block_visitor_t)(void *context, uint8_t id,
        const uint8_t *data, uint16_t size);

/* 校验 VBT/BDB 头并登记 BDB 范围；所有乘加与越界在入口拒绝。 */
int igfx_gen9_vbt_parse(const uint8_t *data, size_t length, igfx_gen9_vbt_t *out);

/* 按 BDB 物理顺序遍历块；遇到截断/越界块返回负值。 */
int igfx_gen9_vbt_for_each_block(const igfx_gen9_vbt_t *vbt,
        igfx_gen9_vbt_block_visitor_t visitor, void *context);

const uint8_t *igfx_gen9_vbt_find_block(const igfx_gen9_vbt_t *vbt, uint8_t id,
        uint16_t *out_size);

size_t igfx_gen9_vbt_child_device_count(const igfx_gen9_vbt_t *vbt);
int igfx_gen9_vbt_child_device(const igfx_gen9_vbt_t *vbt, size_t index,
        igfx_gen9_vbt_child_device_t *out);
