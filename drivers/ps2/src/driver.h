#pragma once

#include <stdint.h>

#include "controller.h"
#include "event.h"
#include "keyboard.h"
#include "pointer.h"
#include "ps2_capability.h"

/*
 * PS/2 驱动进程（键鼠同主）。
 *
 * 驱动只认识"装上来的 capability"和"事件去处"：它不建 endpoint、不解析 bootstrap
 * 之外的编排细节、也不决定测试期望哪个键。谁把它拉起来，谁提供 sink 和停止判据。
 *
 * 进程形状：两个线程，各持一条 IRQ leaf（键盘 IRQ 1、指针 IRQ 12），各自阻塞在
 * 自己的 IRQ_WAIT 上。i8042 的输出缓冲不为键鼠分道，只有 status bit5 能区分来源，
 * 所以两个线程都在同一把端口锁内把缓冲读干并按来源分发——不是"各读各的"。
 *
 * boot 结构只有一个 owner（这里）；消费方不要再抄一份字段顺序。
 */

#define ONES_PS2_DRIVER_BOOT_MAGIC UINT64_C(0x4f4e455350533242) /* "ONESPS2B" */

/* 线程角色。键盘角色负责控制器初始化；指针角色等它就绪后才碰端口。 */
#define ONES_PS2_ROLE_KEYBOARD 0u
#define ONES_PS2_ROLE_POINTER 1u
#define ONES_PS2_ROLE_COUNT 2u

typedef struct ones_ps2_driver_boot {
    uint64_t magic;
    uint64_t data_handle;
    uint64_t status_handle;
    /* 两条 IRQ leaf：0x60/0x64 由同一个 owner 持有，中断分成两个等待者。 */
    uint64_t irq_handle;
    uint64_t pointer_irq_handle;
    uint64_t data_port;
    uint64_t status_port;
    uint64_t wait_budget_ns;
    /* 两个线程共享的状态页：root 映射进驱动进程且可写，VA 由 boot 给出。 */
    uint64_t shared_va;
} ones_ps2_driver_boot_t;

typedef struct ones_ps2_driver_shared {
    ones_ps2_capability_io_t io_context;
    ones_ps2_io_ops_t io;
    /* 端口锁：取字节与路由必须原子，否则两个线程会互相吃掉字节。 */
    volatile uint32_t lock;
    /* 0 = 未就绪，1 = 就绪，2 = 初始化失败（init_status 有效）。 */
    volatile uint32_t init_state;
    int64_t init_status;
    ones_ps2_controller_t controller;
    ones_ps2_keyboard_t keyboard;
    ones_ps2_pointer_t pointer;
} ones_ps2_driver_shared_t;

typedef struct ones_ps2_driver_client {
    /* 返回 0 = 已交付；负值 = 交付失败（由键盘层补发 release）。 */
    ones_ps2_event_sink_t sink;
    /*
     * 本角色是否已满足自己的完成判据（键盘 = 期望键的 press+release 交付成功，
     * 指针 = 至少一次移动交付成功）。两个线程都完成时进程才收尾。
     */
    int (*done)(void *context, uint32_t role);
    void *context;
} ones_ps2_driver_client_t;

/*
 * 跑一个角色的驱动线程：键盘角色做控制器初始化（打开 AUX、两路中断、扫描与
 * 上报）与排空；两个角色各自 ARM 自己的 IRQ，每次投递读干缓冲并把事件交给
 * sink，直到两侧都完成或预算用尽。
 * 返回 0 = 两个角色都完成；其余为具体失败码（见 driver.c 的编号表）。
 */
uint64_t ones_ps2_driver_thread(const ones_ps2_driver_boot_t *boot,
        const ones_ps2_driver_client_t *client, uint32_t role);
