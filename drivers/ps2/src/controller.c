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

/*
 * 读一个回复字节。want_aux：1 = 只接受 AUX 设备的回复，0 = 只接受键盘路径的
 * 回复，-1 = 两者都收。来源不符时不消费这个字节（留在缓冲里由对应消费者
 * 处理），否则键鼠同主时会把对方的字节吞掉。
 */
static int read_data_byte_from(const ones_ps2_io_ops_t *io, uint8_t *out,
        int want_aux)
{
    for (unsigned i = 0; i < ONES_PS2_SPIN_BUDGET; i++) {
        uint8_t status = 0;
        if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
            return -1;
        if (!(status & ONES_PS2_STATUS_OUTPUT_FULL))
            continue;
        int from_aux = (status & ONES_PS2_STATUS_AUX_DATA) != 0;
        if (want_aux >= 0 && from_aux != want_aux)
            return -4;
        return io->read(ONES_PS2_DATA_PORT, out, io->context) == 0 ? 0 : -2;
    }
    return -5;
}

static int read_data_byte(const ones_ps2_io_ops_t *io, uint8_t *out)
{
    /* 键盘路径的回复不带 AUX 标记。 */
    return read_data_byte_from(io, out, 0);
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

/*
 * AUX 设备命令：先往 0x64 写 0xD4 前缀，再把命令写到 0x60，回复从 AUX
 * 通道读回 0xFA。前缀没有回复，命令有。鼠标与键盘的命令字节空间重叠
 * （0xF4 都是"开始上报"），所以前缀不能省。
 */
static int send_aux_command(ones_ps2_controller_t *controller, uint8_t value)
{
    const ones_ps2_io_ops_t *io = controller->io;
    uint8_t reply = 0;
    /* 0xFE 只重发一次：再失败就是真错误，不无限重试。 */
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        if (controller_write(io, ONES_PS2_STATUS_PORT,
                ONES_PS2_CMD_AUX_PREFIX) != 0)
            return -1;
        if (controller_write(io, ONES_PS2_DATA_PORT, value) != 0)
            return -2;
        if (read_data_byte_from(io, &reply, 1) != 0)
            return -3;
        if (reply != ONES_PS2_DEV_RESEND)
            break;
    }
    return reply == ONES_PS2_DEV_ACK ? 0 : -7;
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
        const ones_ps2_io_ops_t *io, uint32_t targets)
{
    if (!controller || !io || !io->read || !io->write)
        return -1;
    uint32_t known = ONES_PS2_TARGET_KEYBOARD | ONES_PS2_TARGET_POINTER;
    if ((targets & known) == 0 || (targets & ~known) != 0)
        return -1;
    *controller = (ones_ps2_controller_t) {
        .io = io,
        .scan_set = 2,
    };

    /* 先排空：握手期间读到的字节必须真的是命令回复。 */
    if (ones_ps2_flush(controller) != 0)
        return -2;

    /*
     * AUX 转发：只有指针消费者存在时才打开。键盘独占通道时必须关掉，
     * 否则鼠标字节会混进键盘握手（历史上正是 0xA7 在这里写死的）。
     */
    if (targets & ONES_PS2_TARGET_POINTER) {
        if (controller_write(io, ONES_PS2_STATUS_PORT,
                ONES_PS2_CMD_ENABLE_AUX) != 0)
            return -3;
        controller->aux_present = 1;
    } else if (controller_write(io, ONES_PS2_STATUS_PORT,
            ONES_PS2_CMD_DISABLE_AUX) != 0) {
        return -3;
    }

    /* 读配置字节，关闭 translation（Set 2 直通），中断位按目标开关。 */
    if (controller_write(io, ONES_PS2_STATUS_PORT,
            ONES_PS2_CMD_READ_CONFIG) != 0)
        return -4;
    uint8_t config = 0;
    if (read_data_byte(io, &config) != 0)
        return -5;
    config &= (uint8_t)~ONES_PS2_CONFIG_TRANSLATION;
    config = (targets & ONES_PS2_TARGET_KEYBOARD)
        ? (uint8_t)(config | ONES_PS2_CONFIG_KBD_IRQ)
        : (uint8_t)(config & ~ONES_PS2_CONFIG_KBD_IRQ);
    config = (targets & ONES_PS2_TARGET_POINTER)
        ? (uint8_t)(config | ONES_PS2_CONFIG_AUX_IRQ)
        : (uint8_t)(config & ~ONES_PS2_CONFIG_AUX_IRQ);
    if (controller_write(io, ONES_PS2_STATUS_PORT,
            ONES_PS2_CMD_WRITE_CONFIG) != 0)
        return -6;
    if (controller_write(io, ONES_PS2_DATA_PORT, config) != 0)
        return -7;
    controller->config = config;

    if (targets & ONES_PS2_TARGET_POINTER) {
        /* 先设默认值（100 Hz、1:1、关上报），再显式打开上报。 */
        if (send_aux_command(controller, ONES_PS2_DEV_SET_DEFAULTS) != 0)
            return -13;
        if (send_aux_command(controller, ONES_PS2_DEV_ENABLE_REPORTING) != 0)
            return -14;
    }

    if (!(targets & ONES_PS2_TARGET_KEYBOARD))
        return 0;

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

int ones_ps2_take(ones_ps2_controller_t *controller, uint8_t *out, int *aux)
{
    if (!controller || !controller->io || !out)
        return -1;
    const ones_ps2_io_ops_t *io = controller->io;
    uint8_t status = 0;
    if (io->read(ONES_PS2_STATUS_PORT, &status, io->context) != 0)
        return -2;
    if (!(status & ONES_PS2_STATUS_OUTPUT_FULL))
        return 0;
    uint8_t value = 0;
    if (io->read(ONES_PS2_DATA_PORT, &value, io->context) != 0)
        return -3;
    *out = value;
    if (aux)
        *aux = (status & ONES_PS2_STATUS_AUX_DATA) != 0;
    return 1;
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
    /* AUX 字节不取走：留给指针消费者，键盘路径上它等于"没有数据"。 */
    if (status & ONES_PS2_STATUS_AUX_DATA)
        return -3;
    uint8_t value = 0;
    if (io->read(ONES_PS2_DATA_PORT, &value, io->context) != 0)
        return -4;
    *out = value;
    return 1;
}
