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
    /*
     * probe 侧的共享记分页：两个驱动线程各在自己的栈上有局部变量，但"看到了
     * 什么"必须是同一份，否则两个线程各记各的，完成判据永远不成立。
     */
    uint64_t probe_va;
} ps2_probe_driver_boot_t;

/*
 * 驱动线程看到的交付情况。sink 由两个线程共用，字段用原子读改写。
 * 指针侧只要求"至少一次真实位移"：QEMU 的空包（无位移无按键变化）不产事件。
 */
typedef struct ps2_probe_sink_state {
    uint64_t expected_code;
    volatile uint32_t saw_press;
    volatile uint32_t saw_release;
    volatile uint32_t saw_move;
    volatile uint32_t moves;
} ps2_probe_sink_state_t;

#define PS2_PROBE_CLIENT_BOOT_MAGIC UINT64_C(0x4f4e455350533243) /* "ONESPS2C" */

typedef struct ps2_probe_client_boot {
    uint64_t magic;
    uint64_t event_handle;
    uint64_t expected_code;
    uint64_t wait_budget_ns;
    /* 非 0 = 客户端必须等到一次真实指针位移（否则只证明键盘链路）。 */
    uint64_t require_pointer;
    /* 第一条移动事件的期望 dx：注入的位移量应该原样到客户端，round-trip 证据。 */
    int64_t expected_dx;
} ps2_probe_client_boot_t;
