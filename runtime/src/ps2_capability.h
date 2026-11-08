#pragma once

#include <stdint.h>

#include "../../drivers/ps2/src/controller.h"

/*
 * 把两个已安装的 PIO capability 适配成控制器状态机要的 read/write 回调。
 * 端口号到 handle 的映射由调用者给出：控制器只认 0x60/0x64，其余端口
 * 直接失败，不允许悄悄落到别的范围。
 */
typedef struct ones_ps2_capability_io {
    uint64_t data_handle;
    uint64_t status_handle;
    uint16_t data_port;
    uint16_t status_port;
} ones_ps2_capability_io_t;

/* 填好 io->ops，使其通过公开 PIO_READ/PIO_WRITE 访问控制器端口。 */
void ones_ps2_capability_ops(ones_ps2_capability_io_t *context,
        ones_ps2_io_ops_t *ops);
