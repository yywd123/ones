#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct ones_hid_key_event {
	uint8_t usage;
	uint8_t pressed;
} ones_hid_key_event_t;

typedef struct ones_hid_boot_keyboard {
	uint8_t keys[6];
	uint8_t modifiers;
} ones_hid_boot_keyboard_t;

void ones_hid_boot_keyboard_reset(ones_hid_boot_keyboard_t *keyboard);

/*
 * 比较两份 boot keyboard report，输出按键/修饰键的 press/release 转换。
 * 返回转换条数；事件数组不足时返回 -ENOSPC 且不更新状态。
 */
int ones_hid_boot_keyboard_update(ones_hid_boot_keyboard_t *keyboard,
		const uint8_t keys[6], uint8_t modifiers,
		ones_hid_key_event_t *events, unsigned capacity);

/* HID Keyboard/Keypad page 0x07 -> 简单 US 布局 ASCII；未知 usage 返回 0。 */
int ones_hid_keymap_ascii(uint8_t usage, bool shift, char *out);
