#pragma once

#include <stdint.h>

#include "input_event.h"

/*
 * PS/2 驱动对外事件记录现在直接复用跨驱动归一化记录
 * `ones_input_event_t`（24 字节线格式）。键盘 code 是 HID usage，
 * 指针 code/buttons/dx/dy 语义保持不变。
 */
typedef ones_input_event_t ones_ps2_event_t;

#define ONES_PS2_EVENT_KIND_KEY ONES_INPUT_EVENT_KIND_KEY
#define ONES_PS2_EVENT_KIND_POINTER ONES_INPUT_EVENT_KIND_POINTER
#define ONES_PS2_EVENT_PRESSED ONES_INPUT_EVENT_PRESSED
#define ONES_PS2_EVENT_SYNTHESIZED ONES_INPUT_EVENT_SYNTHESIZED

/* 指针事件 buttons 位（与 PS/2 包首字节的低三位一致）。 */
#define ONES_PS2_BUTTON_LEFT 0x01u
#define ONES_PS2_BUTTON_RIGHT 0x02u
#define ONES_PS2_BUTTON_MIDDLE 0x04u

_Static_assert(sizeof(ones_ps2_event_t) == 24,
	"PS/2 event wire layout must stay compatible with input_event.h");

typedef int (*ones_ps2_event_sink_t)(void *context,
        const ones_ps2_event_t *event);
