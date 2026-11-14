#pragma once

#include <stdint.h>

#include "driver.h"

/*
 * probe 侧的引导结构：驱动自己的 boot 是前缀（唯一 owner 在 drivers/ps2/src/driver.h），
 * probe 只往后追加它自己的字段。main.c 和 child.c 都从这里取，不再各抄一份字段。
 */

typedef struct ps2_probe_driver_boot {
    ones_ps2_driver_boot_t driver;
    /* endpoint send cap：事件出口，由 probe 建立并派生。 */
    uint64_t event_handle;
} ps2_probe_driver_boot_t;

#define PS2_PROBE_CLIENT_BOOT_MAGIC UINT64_C(0x4f4e455350533243) /* "ONESPS2C" */

typedef struct ps2_probe_client_boot {
    uint64_t magic;
    uint64_t event_handle;
    uint64_t expected_code;
    uint64_t wait_budget_ns;
    uint64_t reserved;
} ps2_probe_client_boot_t;
