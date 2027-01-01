#include "keyboard.h"
#include "keymap_set2_to_hid.h"

#define ONES_PS2_CODE_LIMIT 512u

static int bit_test(const uint8_t *bits, uint16_t code)
{
    if (code >= ONES_PS2_CODE_LIMIT)
        return 0;
    return (bits[code >> 3] >> (code & 7)) & 1;
}

static void bit_set(uint8_t *bits, uint16_t code, int value)
{
    if (code >= ONES_PS2_CODE_LIMIT)
        return;
    if (value)
        bits[code >> 3] |= (uint8_t)(1u << (code & 7));
    else
        bits[code >> 3] &= (uint8_t)~(1u << (code & 7));
}

void ones_ps2_keyboard_reset(ones_ps2_keyboard_t *keyboard)
{
    if (!keyboard)
        return;
    *keyboard = (ones_ps2_keyboard_t){0};
}

static int emit(ones_ps2_keyboard_t *keyboard, uint16_t code, uint16_t flags,
        ones_ps2_event_sink_t sink, void *context)
{
    ones_ps2_event_t event = {
        .sequence = keyboard->sequence,
        .kind = ONES_PS2_EVENT_KIND_KEY,
        .code = code,
        .flags = flags,
        .dropped = keyboard->dropped,
    };
    if (sink && sink(context, &event) != 0) {
        keyboard->dropped++;
        keyboard->unreliable = 1;
        return -1;
    }
    keyboard->sequence++;
    bit_set(keyboard->delivered, code, (flags & ONES_PS2_EVENT_PRESSED) != 0);
    return 0;
}

int ones_ps2_keyboard_resync(ones_ps2_keyboard_t *keyboard,
        ones_ps2_event_sink_t sink, void *context)
{
    if (!keyboard)
        return -1;
    for (uint16_t code = 0; code < ONES_PS2_CODE_LIMIT; code++) {
        if (!bit_test(keyboard->delivered, code))
            continue;
        /* 补发失败的键保留在表里，下次再试；不把它当成已释放。 */
        if (emit(keyboard, code, ONES_PS2_EVENT_SYNTHESIZED, sink, context) != 0)
            return -1;
    }
    keyboard->unreliable = 0;
    return 0;
}

int ones_ps2_keyboard_byte(ones_ps2_keyboard_t *keyboard, uint8_t byte,
        ones_ps2_event_sink_t sink, void *context)
{
    if (!keyboard)
        return -1;
    /*
     * 交付不可靠时先补一致性：客户端可能还认为某些键按着，而驱动已经丢了
     * 对应的 release。补发失败说明客户端仍不可达，本字节的事件只能丢。
     */
    if (keyboard->unreliable
            && ones_ps2_keyboard_resync(keyboard, sink, context) != 0) {
        keyboard->dropped++;
        return -1;
    }
    struct ps2_key event;
    int decoded = ps2_key_byte(&keyboard->decoder, byte, &event);
    if (decoded != 1)
        return 0;
    uint16_t usage = ones_ps2_keymap_set2_to_hid(event.code);
    if (usage == 0)
        return 0;
    uint16_t flags = event.pressed ? ONES_PS2_EVENT_PRESSED : 0;
    return emit(keyboard, usage, flags, sink, context) == 0 ? 1 : -1;
}
