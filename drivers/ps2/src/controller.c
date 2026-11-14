#include "controller.h"

#include "decode.h"

/*
 * 有限重试预算：控制器在真实硬件上可能在输入缓冲满时短暂拒绝写入。
 * 预算用尽就失败，不在这里无限自旋——慢路径不属于驱动状态机。
 */
#define ONES_PS2_SPIN_BUDGET 20000u

static int wait_input_clear(const ones_ps2_io_ops_t *io)
{
    for (unsigned i = 0; i < ONES_PS2_SPIN_BUDGET; i++) {
        uint8_t status = 0;
        if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
            return -1;
        if (!(status & ONES_PS2_STATUS_INPUT_FULL))
            return 0;
    }
    return -2;
}

static int controller_write(const ones_ps2_io_ops_t *io, uint16_t port,
        uint8_t value)
{
    int ret = wait_input_clear(io);
    if (ret != 0)
        return ret;
    return io->write(port, value, io->context) == 0 ? 0 : -3;
}

static int read_data_byte(const ones_ps2_io_ops_t *io, uint8_t *out)
{
    for (unsigned i = 0; i < ONES_PS2_SPIN_BUDGET; i++) {
        uint8_t status = 0;
        if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
            return -1;
        if (!(status & ONES_PS2_STATUS_OUTPUT_FULL))
            continue;
        /* AUX 字节不属于键盘；丢弃而不是当成扫描码。 */
        if (status & ONES_PS2_STATUS_AUX_DATA)
            return -4;
        return io->read(ONES_PS2_DATA_PORT, out, io->context) == 0 ? 0 : -2;
    }
    return -5;
}

static int send_device_command(ones_ps2_controller_t *controller, uint8_t value)
{
    if (controller_write(controller->io, ONES_PS2_DATA_PORT, value) != 0)
        return -1;
    uint8_t reply = 0;
    if (read_data_byte(controller->io, &reply) != 0)
        return -2;
    if (reply == ONES_PS2_DEV_RESEND) {
        /* 只重发一次：再失败就是真错误，不无限重试。 */
        if (controller_write(controller->io, ONES_PS2_DATA_PORT, value) != 0)
            return -3;
        if (read_data_byte(controller->io, &reply) != 0)
            return -4;
    }
    return reply == ONES_PS2_DEV_ACK ? 0 : -5;
}

int ones_ps2_flush(ones_ps2_controller_t *controller)
{
    if (!controller || !controller->io || !controller->io->read)
        return -1;
    const ones_ps2_io_ops_t *io = controller->io;
    for (unsigned i = 0; i < ONES_PS2_SPIN_BUDGET; i++) {
        uint8_t status = 0;
        if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
            return -2;
        if (!(status & ONES_PS2_STATUS_OUTPUT_FULL))
            return 0;
        /*
         * AUX 字节也读走：鼠标数据不属于键盘，留在缓冲里同样会让下一次
         * 握手读错字节。丢弃而不是交给任何人。
         */
        uint8_t discarded = 0;
        if (io->read(ONES_PS2_DATA_PORT, &discarded, io->context) != 0)
            return -3;
    }
    return -4;
}

int ones_ps2_controller_init(ones_ps2_controller_t *controller,
        const ones_ps2_io_ops_t *io)
{
    if (!controller || !io || !io->read || !io->write)
        return -1;
    *controller = (ones_ps2_controller_t) {
        .io = io,
        .scan_set = 2,
    };

    /* 先排空：握手期间读到的字节必须真的是命令回复。 */
    if (ones_ps2_flush(controller) != 0)
        return -2;

    /* 关闭 AUX 转发：键盘字节与鼠标字节共用数据端口，先隔离出来。 */
    if (controller_write(io, ONES_PS2_STATUS_PORT,
            ONES_PS2_CMD_DISABLE_AUX) != 0)
        return -3;

    /* 读配置字节，关闭 translation（Set 2 直通），打开键盘中断。 */
    if (controller_write(io, ONES_PS2_STATUS_PORT,
            ONES_PS2_CMD_READ_CONFIG) != 0)
        return -4;
    uint8_t config = 0;
    if (read_data_byte(io, &config) != 0)
        return -5;
    config &= (uint8_t)~ONES_PS2_CONFIG_TRANSLATION;
    config &= (uint8_t)~ONES_PS2_CONFIG_AUX_IRQ;
    config |= ONES_PS2_CONFIG_KBD_IRQ;
    if (controller_write(io, ONES_PS2_STATUS_PORT,
            ONES_PS2_CMD_WRITE_CONFIG) != 0)
        return -6;
    if (controller_write(io, ONES_PS2_DATA_PORT, config) != 0)
        return -7;
    controller->config = config;

    /* 显式设定 Set 2，再读回确认：不假设控制器默认值。 */
    if (controller_write(io, ONES_PS2_DATA_PORT,
            ONES_PS2_DEV_SET_SCAN_SET) != 0)
        return -8;
    uint8_t ack = 0;
    if (read_data_byte(io, &ack) != 0 || ack != ONES_PS2_DEV_ACK)
        return -9;
    if (controller_write(io, ONES_PS2_DATA_PORT, 2) != 0)
        return -10;
    if (read_data_byte(io, &ack) != 0 || ack != ONES_PS2_DEV_ACK)
        return -11;

    if (send_device_command(controller, ONES_PS2_DEV_ENABLE_SCANNING) != 0)
        return -12;
    return 0;
}

int ones_ps2_poll(ones_ps2_controller_t *controller, uint8_t *out)
{
    if (!controller || !controller->io || !out)
        return -1;
    const ones_ps2_io_ops_t *io = controller->io;
    uint8_t status = 0;
    if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
        return -2;
    if (!(status & ONES_PS2_STATUS_OUTPUT_FULL))
        return 0;
    if (status & ONES_PS2_STATUS_AUX_DATA)
        return -3;
    uint8_t value = 0;
    if (io->read(ONES_PS2_DATA_PORT, &value, io->context) != 0)
        return -4;
    *out = value;
    return 1;
}
