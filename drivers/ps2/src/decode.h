#pragma once
#include <stdint.h>
#include <stdbool.h>

/* 私有Set 2解析；控制器必须关闭translation并验证scan set，回复字节不得送入本解析器。
 * 返回1=产出一个键事件（任意 Set 2 码，不做键义过滤），0=序列未完成/有界丢弃，
 * -1=非法或暂不支持（Pause 的 E1 序列、错帧）。
 * controller超时、丢字节、parity错误或重启时必须reset；此处不拥有时钟和按键状态。
 */
struct ps2_keyboard { uint8_t extended, release, discard; };
struct ps2_key { uint16_t code; bool pressed; };
void ps2_keyboard_reset(struct ps2_keyboard *keyboard);
int ps2_key_byte(struct ps2_keyboard *keyboard, uint8_t byte, struct ps2_key *event);
