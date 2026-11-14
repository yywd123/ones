#pragma once

#include <stdint.h>

#define ONES_PS2_MAX_IO 2

/* 一个固件 PS/2 设备声明的资源。控制器有两个不连续端口（数据/命令），各自独立。 */
typedef struct ones_ps2_resources {
    uint32_t present;
    uint32_t io_count;
    struct {
        uint64_t base;
        uint64_t length;
    } io[ONES_PS2_MAX_IO];
    uint64_t irq;
    uint32_t trigger;
    uint32_t polarity;
} ones_ps2_resources_t;

/*
 * i8042 后面的两个设备：PNP0303（键盘）与 PNP0F13（指针）。
 * 一次命名空间走查同时取两者——uACPI 在 guest 里只能初始化一次。
 *
 * 资源按固件原样记录、不做解释：键鼠要什么形状由各自的消费者断言。
 */
typedef struct ones_ps2_discovery {
    ones_ps2_resources_t keyboard;
    ones_ps2_resources_t mouse;
} ones_ps2_discovery_t;

/*
 * 只读发现：查找两个固件设备，读各自 _CRS。
 * 返回 0 表示键盘存在（指针可以缺席，看 mouse.present）；负值表示具体失败类别，
 * 调用者不得伪造候选。本函数不访问 IO/PCI，也不发布设备。
 */
int ones_firmware_discover_ps2(uint64_t window_handle, uint32_t region_count,
        uint64_t rsdp_physical, ones_ps2_discovery_t *out);
