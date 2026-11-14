#pragma once

#include <stdint.h>

#include "keyboard.h"

/*
 * PS/2 键盘驱动进程。
 *
 * 驱动只认识"装上来的 capability"和"事件去处"：它不建 endpoint、不解析 bootstrap
 * 之外的编排细节、也不决定测试期望哪个键。谁把它拉起来，谁提供 sink 和停止判据。
 *
 * boot 结构只有一个 owner（这里）；消费方不要再抄一份字段顺序。
 */

#define ONES_PS2_DRIVER_BOOT_MAGIC UINT64_C(0x4f4e455350533242) /* "ONESPS2B" */

typedef struct ones_ps2_driver_boot {
    uint64_t magic;
    uint64_t data_handle;
    uint64_t status_handle;
    uint64_t irq_handle;
    uint64_t data_port;
    uint64_t status_port;
    uint64_t wait_budget_ns;
} ones_ps2_driver_boot_t;

typedef struct ones_ps2_driver_client {
    /* 返回 0 = 已交付；负值 = 交付失败（由键盘层补发 release）。 */
    ones_ps2_event_sink_t sink;
    /* 返回非 0 = 结束事件循环；驱动会 ACK 并保持 IRQ masked。 */
    int (*stop)(void *context);
    void *context;
} ones_ps2_driver_client_t;

/*
 * 跑一次键盘驱动：初始化控制器、排空、ARM IRQ、每次投递读干缓冲并把事件交给 sink，
 * 直到 client->stop 成立或预算用尽。
 * 返回 0 = 由 client 正常结束；其余为具体失败码（见 driver.c 的编号）。
 */
uint64_t ones_ps2_driver_run(const ones_ps2_driver_boot_t *boot,
        const ones_ps2_driver_client_t *client);
