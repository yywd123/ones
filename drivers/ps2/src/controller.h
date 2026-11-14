#pragma once

#include <stdint.h>

/*
 * PS/2 控制器（i8042）状态机：只做第一消费者需要的子集。
 *
 * 硬件前提：
 *   - 数据端口 0x60、命令/状态端口 0x64 由同一个 owner 持有；
 *   - 关闭 translation，只解析 Set 2 扫描码；
 *   - 命令回复（0xFA/0xFE/0xEE 等）不得进入按键解析器。
 *
 * 本模块不拥有时钟和按键状态表；调用者用 ones_ps2_poll() 驱动，
 * 每轮最多消费有限字节，不在这里死等硬件。
 */

#define ONES_PS2_DATA_PORT 0x60u
#define ONES_PS2_STATUS_PORT 0x64u

#define ONES_PS2_STATUS_OUTPUT_FULL 0x01u
#define ONES_PS2_STATUS_INPUT_FULL 0x02u
#define ONES_PS2_STATUS_AUX_DATA 0x20u

/* 命令字节。 */
#define ONES_PS2_CMD_READ_CONFIG 0x20u
#define ONES_PS2_CMD_WRITE_CONFIG 0x60u
#define ONES_PS2_CMD_DISABLE_AUX 0xA7u
#define ONES_PS2_CMD_ENABLE_AUX 0xA8u
#define ONES_PS2_CMD_DISABLE_KBD 0xADu
#define ONES_PS2_CMD_ENABLE_KBD 0xAEu

/* 设备命令。 */
#define ONES_PS2_DEV_ENABLE_SCANNING 0xF4u
#define ONES_PS2_DEV_SET_SCAN_SET 0xF0u
#define ONES_PS2_DEV_ACK 0xFAu
#define ONES_PS2_DEV_RESEND 0xFEu
#define ONES_PS2_DEV_SELF_TEST_OK 0xAAu

/* 配置字节位。 */
#define ONES_PS2_CONFIG_KBD_IRQ 0x01u
#define ONES_PS2_CONFIG_AUX_IRQ 0x02u
#define ONES_PS2_CONFIG_TRANSLATION 0x40u

/*
 * 端口访问回调。返回 0 表示成功；非 0 表示该次访问失败（超时/拒绝）。
 * 实现必须复用 production 的 PIO capability 路径，不得直接 io_in/out。
 */
typedef struct ones_ps2_io_ops {
    int (*read)(uint16_t port, uint8_t *out, void *context);
    int (*write)(uint16_t port, uint8_t value, void *context);
    void *context;
} ones_ps2_io_ops_t;

typedef struct ones_ps2_controller {
    const ones_ps2_io_ops_t *io;
    uint8_t config;
    uint8_t scan_set;
    int aux_present;
    /* 命令回复状态：等待 ACK 的剩余字节数，0 表示当前不在等回复。 */
    uint8_t awaiting_ack;
    uint8_t pending_command;
} ones_ps2_controller_t;

/*
 * 排空控制器输出缓冲。初始化前必须先做：驱动还没有按键消费者，
 * 上电或前一代 boot loader 可能留下数据；握手期间读到的第一个字节
 * 若其实是残留扫描码，配置字节/ACK 校验就会失步。
 * 返回 0 表示缓冲已空；负值表示状态端口读取失败或排空预算用尽。
 */
int ones_ps2_flush(ones_ps2_controller_t *controller);

/*
 * 初始化：排空残留、关闭 translation、关闭 AUX 转发、验证 scan set 为 2、
 * 使能扫描。
 * 返回 0 成功；负值表示具体失败，调用者不得继续把字节送进解析器。
 */
int ones_ps2_controller_init(ones_ps2_controller_t *controller,
        const ones_ps2_io_ops_t *io);

/*
 * 读取一个字节（如果状态端口报告有数据）。
 * 返回 1 表示读到一个字节；0 表示当前无数据；负值表示状态/读取失败。
 * 字节已从控制器取出，调用者负责区分命令回复与扫描码。
 */
int ones_ps2_poll(ones_ps2_controller_t *controller, uint8_t *out);
