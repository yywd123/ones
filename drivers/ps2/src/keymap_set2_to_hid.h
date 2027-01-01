#pragma once

#include <stdint.h>

/*
 * Set 2 make code -> HID Keyboard/Keypad page 0x07 usage。
 * 解码器只分帧；这一层统一 PS/2 与 USB HID 的码空间，未覆盖的键返回 0。
 */
uint16_t ones_ps2_keymap_set2_to_hid(uint16_t set2_code);
