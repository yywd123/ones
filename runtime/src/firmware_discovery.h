#pragma once

#include <stdint.h>

typedef struct ones_com2_discovery {
    uint64_t io_base;
    uint64_t io_length;
    uint64_t irq;
    uint8_t trigger;
    uint8_t polarity;
} ones_com2_discovery_t;

/*
 * 只读发现：建立 firmware window/uACPI，查找 PNP0501 + UID 2，读取 _CRS。
 * 返回 0 表示找到并填好 out；负值表示具体失败类别，调用者不得伪造候选。
 * 本函数不访问 PCI/IO，也不发布设备。
 */
int ones_firmware_discover_com2(uint64_t window_handle, uint32_t region_count,
        uint64_t rsdp_physical, ones_com2_discovery_t *out);
