#include "pointer.h"

/* 包首字节的位含义。 */
#define ONES_PS2_PACKET_ALWAYS_ONE 0x08u
#define ONES_PS2_PACKET_BUTTONS 0x07u
#define ONES_PS2_PACKET_X_OVERFLOW 0x40u
#define ONES_PS2_PACKET_Y_OVERFLOW 0x80u

static int emit(ones_ps2_pointer_t *pointer, int8_t dx, int8_t dy,
        uint8_t buttons, ones_ps2_event_sink_t sink, void *context)
{
    ones_ps2_event_t event = {
        .sequence = pointer->sequence,
        .kind = ONES_PS2_EVENT_KIND_POINTER,
        .code = buttons,
        .flags = 0,
        .dropped = pointer->dropped,
        .dx = dx,
        .dy = dy,
        .buttons = buttons,
    };
    if (sink && sink(context, &event) != 0) {
        pointer->dropped++;
        /* 状态表只有按键：位移丢了就是丢了，用 dropped 让客户端知道。 */
        pointer->buttons = buttons;
        return -1;
    }
    pointer->sequence++;
    pointer->buttons = buttons;
    return 1;
}

int ones_ps2_pointer_byte(ones_ps2_pointer_t *pointer, uint8_t byte,
        ones_ps2_event_sink_t sink, void *context)
{
    if (!pointer)
        return -1;
    if (pointer->index == 0 && !(byte & ONES_PS2_PACKET_ALWAYS_ONE)) {
        /*
         * 失步：包首 bit3 必须为 1。把它当包首收下去会让后面两个字节错位，
         * 所以直接丢掉并重新对齐到下一个包首。
         */
        pointer->dropped++;
        return 0;
    }
    pointer->packet[pointer->index++] = byte;
    if (pointer->index < ONES_PS2_POINTER_PACKET_BYTES)
        return 0;
    pointer->index = 0;

    uint8_t first = pointer->packet[0];
    if (first & (ONES_PS2_PACKET_X_OVERFLOW | ONES_PS2_PACKET_Y_OVERFLOW)) {
        /* 溢出包：位移值不可信，丢掉整包而不是给出一个假的移动量。 */
        pointer->dropped++;
        return 0;
    }
    int8_t dx = (int8_t)pointer->packet[1];
    int8_t dy = (int8_t)pointer->packet[2];
    /* IMPS/2 的 Y 轴向上为正，与 HID 屏幕坐标相反；这里保留设备方向，不做翻转。 */
    uint8_t buttons = first & ONES_PS2_PACKET_BUTTONS;

    if (dx == 0 && dy == 0 && buttons == pointer->buttons)
        return 0;
    return emit(pointer, dx, dy, buttons, sink, context);
}
