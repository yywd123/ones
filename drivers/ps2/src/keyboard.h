#pragma once

#include <stdint.h>

#include "decode.h"

/*
 * 键盘事件与"客户端已经看到什么"的记录。
 *
 * 事件里的 flags 只表达一件事：这条 release 是不是驱动补发的。补发发生在
 * 交付失败（endpoint 满/客户端不在）之后，客户端据此知道自己的按下表可能
 * 落后于硬件，但不会永久卡键。
 */

#define ONES_PS2_EVENT_PRESSED 0x0001u
#define ONES_PS2_EVENT_SYNTHESIZED 0x0002u

/*
 * 事件种类。客户端要能区分键盘与指针，而不是靠 code 空间恰好不重叠。
 * 新增种类是 additive：已有种类编号不改。
 */
#define ONES_PS2_EVENT_KIND_KEY 1u
#define ONES_PS2_EVENT_KIND_POINTER 2u

typedef struct ones_ps2_event {
    uint64_t sequence;
    uint16_t kind;
    uint16_t code;
    uint16_t flags;
    uint16_t reserved;
    /* 累计丢弃数：客户端可用它判断"看到的事件不完整"。 */
    uint32_t dropped;
} ones_ps2_event_t;

typedef int (*ones_ps2_event_sink_t)(void *context,
        const ones_ps2_event_t *event);

typedef struct ones_ps2_keyboard {
    struct ps2_keyboard decoder;
    /* 客户端认为按下的键位（512 bit，覆盖 E0/E1 扩展码）。 */
    uint8_t delivered[64];
    uint32_t dropped;
    uint64_t sequence;
    /* 上一次交付失败且尚未 resync。 */
    int unreliable;
} ones_ps2_keyboard_t;

void ones_ps2_keyboard_reset(ones_ps2_keyboard_t *keyboard);

/*
 * 喂一个扫描码字节。产生事件时通过 sink 交付；返回 1 = 交付了一条事件，
 * 0 = 没有事件（前缀/未知键），负值 = 交付失败（已记入 dropped，客户端视图
 * 由下一次 resync 修复）。
 */
int ones_ps2_keyboard_byte(ones_ps2_keyboard_t *keyboard, uint8_t byte,
        ones_ps2_event_sink_t sink, void *context);

/*
 * 为"客户端认为按下、但驱动已无法继续保证"的键补发 release，使客户端的
 * 按下表回到一致状态。返回 0 = 全部补发成功，负值 = 仍有未补发的键。
 */
int ones_ps2_keyboard_resync(ones_ps2_keyboard_t *keyboard,
        ones_ps2_event_sink_t sink, void *context);
