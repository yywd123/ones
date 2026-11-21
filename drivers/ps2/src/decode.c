#include "decode.h"

void ps2_keyboard_reset(struct ps2_keyboard *k) {
    *k = (struct ps2_keyboard){0};
}

int ps2_key_byte(struct ps2_keyboard *k, uint8_t byte, struct ps2_key *event) {
    if (k->discard) {
        --k->discard;
        return 0;
    }
    if (byte == 0xe1) {
        /* Pause没有常规break；整段暂不支持，避免尾部被误报成普通按键。 */
        ps2_keyboard_reset(k);
        k->discard = 7;
        return -1;
    }
    if (byte == 0xe0) {
        if (k->extended || k->release) {
            ps2_keyboard_reset(k);
            return -1;
        }
        k->extended = 1;
        return 0;
    }
    if (byte == 0xf0) {
        if (k->release) {
            ps2_keyboard_reset(k);
            return -1;
        }
        k->release = 1;
        return 0;
    }
    /*
     * 0xFA/0xFE/0xFC/0xFD/0xEE 是控制器对命令的回复，不是按键；它们不该被送进
     * 解析器（decode.h 早就写了这条），万一送进来了也按非法帧丢掉。
     */
    if (byte >= 0xf0 || byte == 0) {
        /* 非法帧：连同可能残留的 0xE0/0xF0 状态一起清掉，别污染下一个字节。 */
        ps2_keyboard_reset(k);
        return -1;
    }
    /*
     * 帧结束：任何普通字节都产出一个键事件。
     *
     * 这里只管"帧"（0xE0 扩展前缀、0xF0 断码、0xE1 Pause 序列），不管"键义"——
     * 早先版本带一份 WASD/空格/Enter/Esc/方向键的白名单，那是第一消费者只需要
     * 那几个键时的作用域残留；换别的消费者（面板、shell）就会把按键全吃掉。
     * 键义映射交给消费者：记录里的 code 是 16 位，扩展键用 0x100|byte。
     */
    uint16_t code = (k->extended ? 0x100 : 0) | byte;
    bool pressed = !k->release;
    ps2_keyboard_reset(k);
    *event = (struct ps2_key){ .code = code, .pressed = pressed };
    return 1;
}
