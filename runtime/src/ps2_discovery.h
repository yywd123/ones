#pragma once

#include <stdint.h>

/* PS/2 键盘的一个 IO 范围。控制器有两个不连续端口（数据/命令），各自独立。 */
typedef struct ones_ps2_io_range {
    uint64_t base;
    uint64_t length;
} ones_ps2_io_range_t;

typedef struct ones_ps2_discovery {
    ones_ps2_io_range_t io[2];
    uint8_t io_count;
    uint64_t irq;
    uint8_t trigger;
    uint8_t polarity;
} ones_ps2_discovery_t;

/*
 * 只读发现：查找 PNP0303，读 _CRS，返回控制器端口与 IRQ。
 * 返回 0 表示找到并填好 out；负值表示具体失败类别，调用者不得伪造候选。
 * 本函数不访问 IO/PCI，也不发布设备。
 */
int ones_firmware_discover_ps2_keyboard(uint64_t window_handle,
        uint32_t region_count, uint64_t rsdp_physical,
        ones_ps2_discovery_t *out);
