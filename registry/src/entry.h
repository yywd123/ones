#pragma once

#include <stdint.h>

/*
 * 设备表项：事实段 + 绑定段，两段各有 owner。
 *
 *   事实段（class、位置、资源范围、代际）由拥有该总线枚举 authority 的一方写：
 *   平台/firmware 服务对 ACPI/PCI root，总线驱动对它的下游总线。驱动永远不写事实段。
 *   绑定段（驱动 identity、会话、能力、它看到的代际）由绑定成功的驱动写。
 *
 * 状态：FREE → DISCOVERED → BOUND → DEAD；DEAD 之后只有新的枚举事实（更高代际）
 * 能把它变回 DISCOVERED。这张表不产生任何 authority：它只回答"有什么设备"和
 * "谁在服务它"，resource grant 由 root 分发（见 zero:doc/roadmap/resource-grant-contract.md）。
 */

#define ONES_ENTRY_MAX_RANGES 4

#define ONES_ENTRY_STATE_FREE 0u
#define ONES_ENTRY_STATE_DISCOVERED 1u
#define ONES_ENTRY_STATE_BOUND 2u
#define ONES_ENTRY_STATE_DEAD 3u

#define ONES_ENTRY_SOURCE_ACPI 1u
#define ONES_ENTRY_SOURCE_PCI 2u
#define ONES_ENTRY_SOURCE_BUS 3u

#define ONES_ENTRY_RANGE_PIO 1u
#define ONES_ENTRY_RANGE_MMIO 2u
#define ONES_ENTRY_RANGE_IRQ 3u

#define ONES_ENTRY_BINDING_STATE_READY 0u
#define ONES_ENTRY_BINDING_STATE_FAULT 1u

#define ONES_ENTRY_OK 0
#define ONES_ENTRY_EINVAL (-1)
#define ONES_ENTRY_ESTALE (-2) /* 你看到的代际已经不是当前代际 */
#define ONES_ENTRY_EBUSY (-3)  /* 已经有别的驱动绑定 */
#define ONES_ENTRY_ENOENT (-4) /* 没有这个表项 */
#define ONES_ENTRY_EPERM (-5)  /* 这个 owner 不能做这个转移 */

typedef struct ones_entry_range {
    uint32_t kind;  /* ONES_ENTRY_RANGE_* */
    uint32_t flags; /* kind 相关：pio/mmio 是 rights 位，irq 是 trigger/polarity */
    uint64_t base;
    uint64_t length;
} ones_entry_range_t;

typedef struct ones_entry_facts {
    uint64_t class_low;
    uint64_t class_high;
    uint64_t locator;    /* 位置：ACPI 命名空间路径或 PCI BDF 等，枚举方定义 */
    uint32_t source;     /* ONES_ENTRY_SOURCE_* */
    uint32_t range_count;
    uint64_t generation; /* 每次（重新）发现由枚举方递增 */
    uint64_t enumerator; /* 建这个表项的枚举 authority identity */
    ones_entry_range_t ranges[ONES_ENTRY_MAX_RANGES];
} ones_entry_facts_t;

typedef struct ones_entry_binding {
    uint64_t driver;          /* 驱动成员 identity */
    uint64_t session;         /* 到驱动的 endpoint handle */
    uint32_t capabilities;    /* 驱动报告的能力位 */
    uint32_t state;           /* ONES_ENTRY_BINDING_STATE_* */
    uint64_t seen_generation; /* 绑定时的事实代际，用于失效判定 */
} ones_entry_binding_t;

typedef struct ones_entry {
    uint32_t state;
    uint32_t reserved;
    ones_entry_facts_t facts;
    ones_entry_binding_t binding;
} ones_entry_t;

void ones_entry_table_init(ones_entry_t *entries, uint32_t count);

/*
 * 枚举方提交事实。按 (source, locator) 匹配已有表项：
 *   新建：generation 必须 >= 1，结果状态 DISCOVERED。
 *   更新：generation 必须严格大于当前代际，否则 ESTALE；若表项原本 BOUND，
 *         绑定失效（绑定段的代际不再是当前代际），`*out_binding_lost` 置 1。
 * DEAD 表项也能用更高代际重新变回 DISCOVERED（设备重新出现）。
 */
int ones_entry_publish(ones_entry_t *entries, uint32_t count,
        const ones_entry_facts_t *facts, uint32_t *out_index,
        int *out_binding_lost);

/*
 * 驱动绑定：要求表项 DISCOVERED 且 seen_generation 等于当前代际。
 * 已经有绑定返回 EBUSY；代际不符返回 ESTALE。
 */
int ones_entry_bind(ones_entry_t *entries, uint32_t count, uint32_t index,
        uint64_t driver, uint64_t session, uint32_t capabilities,
        uint64_t seen_generation);

/* 驱动退出或主动放弃：只有持有该会话的驱动能解绑。 */
int ones_entry_unbind(ones_entry_t *entries, uint32_t count, uint32_t index,
        uint64_t session);

/* 枚举方撤回设备（设备消失）：代际必须匹配，结果 DEAD 且绑定被清掉。 */
int ones_entry_retire(ones_entry_t *entries, uint32_t count, uint32_t index,
        uint64_t generation);

/* 驱动自匹配：找 class 相同且未绑定的表项；没有返回 ENOENT。 */
int ones_entry_find_unbound(const ones_entry_t *entries, uint32_t count,
        uint64_t class_low, uint64_t class_high, uint32_t *out_index);
