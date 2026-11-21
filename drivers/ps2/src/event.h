#pragma once

#include <stdint.h>

/*
 * 跨进程的事件记录：驱动产出、客户端消费。它是线格式（endpoint inline 载荷），
 * 所以不依赖任何一侧的内部状态表。
 *
 * sequence 由各事件源自己维护；客户端只用它观察"有没有丢"的连续性，不做跨源排序。
 */

/* 事件种类。新增种类是 additive：已有种类编号不改。 */
#define ONES_PS2_EVENT_KIND_KEY 1u
#define ONES_PS2_EVENT_KIND_POINTER 2u

/* 键盘事件 flags。 */
#define ONES_PS2_EVENT_PRESSED 0x0001u
#define ONES_PS2_EVENT_SYNTHESIZED 0x0002u

/* 指针事件 buttons 位（与 PS/2 包首字节的低三位一致）。 */
#define ONES_PS2_BUTTON_LEFT 0x01u
#define ONES_PS2_BUTTON_RIGHT 0x02u
#define ONES_PS2_BUTTON_MIDDLE 0x04u

typedef struct ones_ps2_event {
    uint64_t sequence;
    uint16_t kind;
    /* 键盘：Set 2 键码；指针：按键状态（同 buttons）。 */
    uint16_t code;
    uint16_t flags;
    uint16_t reserved;
    /* 累计丢弃数：客户端可用它判断"看到的事件不完整"。 */
    uint32_t dropped;
    /*
     * 指针载荷：只有 kind == POINTER 时有效。追加在记录末尾，读前 16 字节的
     * 消费方仍然兼容；endpoint 的 inline 长度按 sizeof(ones_ps2_event_t) 算。
     */
    int8_t dx;
    int8_t dy;
    uint8_t buttons;
    uint8_t padding;
} ones_ps2_event_t;

typedef int (*ones_ps2_event_sink_t)(void *context,
        const ones_ps2_event_t *event);
