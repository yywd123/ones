#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Set 2 键码 → ASCII 的**消费者侧**映射。
 *
 * 解码器（decode.c）只负责分帧，不认识键义；键义由消费者决定，所以这一层不放进
 * 驱动进程：将来换 HID usage 或做多布局输入，只换这里，不动驱动与事件流。
 *
 * 只覆盖第一版终端需要的键：字母、数字、空格、回车、退格、Tab。
 * 未覆盖的键返回 0（调用方原样忽略），不是错误。
 */
int ones_ps2_keymap_ascii(uint16_t set2_code, bool shift, char *out);

/* Shift 自身的键码（左右都算）。消费者用它维护 shift 状态。 */
bool ones_ps2_keymap_is_shift(uint16_t set2_code);
