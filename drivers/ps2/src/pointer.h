#pragma once

#include <stdint.h>

#include "event.h"

/*
 * PS/2 指针（AUX 口）包解析器。
 *
 * 硬件前提：
 *   - 三字节包，byte0 bit3 恒为 1；它同时是重新对齐的锚点；
 *   - byte0 bit0/1/2 = 左/右/中键，bit4/5 = X/Y 符号，bit6/7 = 溢出；
 *   - byte1/byte2 是 8 位补码的相对位移。
 *
 * 本模块不认识端口、中断与 endpoint：调用者按来源把 AUX 字节喂进来，
 * 事件经 sink 交付。它不做重传与补发——指针没有"按下表"需要 resync。
 */

#define ONES_PS2_POINTER_PACKET_BYTES 3u

typedef struct ones_ps2_pointer {
    uint8_t packet[ONES_PS2_POINTER_PACKET_BYTES];
    /* 当前包已收字节数：0 表示期待包首。 */
    uint8_t index;
    uint8_t buttons;
    uint32_t dropped;
    uint64_t sequence;
} ones_ps2_pointer_t;

/*
 * 喂一个 AUX 字节。返回 1 = 交付了一条指针事件，0 = 包未完成 / 空包 / 失步丢弃，
 * 负值 = 交付失败（已记入 dropped，客户端视图不退步：指针事件本就没有状态表）。
 *
 * "空包"（无位移、无按键变化）不产出事件：QEMU 与真实设备都会周期性发它，
 * 把它当事件会让客户端看到一串"零位移"而无法区分"没动"和"没在动"。
 */
int ones_ps2_pointer_byte(ones_ps2_pointer_t *pointer, uint8_t byte,
        ones_ps2_event_sink_t sink, void *context);
