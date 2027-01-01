#pragma once

#include <stdint.h>

/*
 * 归一化输入事件记录（跨驱动/ broker/消费者共享的线格式）。
 * code 对键盘是 HID Keyboard/Keypad usage，对指针是按钮位。
 * 布局与既有 ones_ps2_event_t 兼容（24 字节）；尚未迁移的驱动可原样复用。
 */
#define ONES_INPUT_EVENT_KIND_KEY 1u
#define ONES_INPUT_EVENT_KIND_POINTER 2u
#define ONES_INPUT_EVENT_PRESSED 0x0001u
#define ONES_INPUT_EVENT_SYNTHESIZED 0x0002u

typedef struct ones_input_event {
	uint64_t sequence;
	uint16_t kind;
	uint16_t code;
	uint16_t flags;
	uint16_t reserved;
	uint32_t dropped;
	int8_t dx;
	int8_t dy;
	uint8_t buttons;
	uint8_t padding;
} ones_input_event_t;

_Static_assert(sizeof(ones_input_event_t) == 24,
	"input event wire layout must stay 24 bytes");
