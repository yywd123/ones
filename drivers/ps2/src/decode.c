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
    uint16_t code = (k->extended ? 0x100 : 0) | byte;
    bool pressed = !k->release;
    ps2_keyboard_reset(k);
    /* 第一消费者所需子集：WASD、空格、Enter、Esc及方向键。未知字节不猜。 */
    switch (code) {
    case 0x1c: case 0x1b: case 0x23: case 0x1d:
    case 0x29: case 0x5a: case 0x76:
    case 0x175: case 0x172: case 0x16b: case 0x174:
        *event = (struct ps2_key){ .code = code, .pressed = pressed };
        return 1;
    default:
        return -1;
    }
}
