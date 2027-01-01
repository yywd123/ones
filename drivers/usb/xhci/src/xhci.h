#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "xhci_desc.h"

/*
 * xHCI 控制器核心的最小 userspace 切片。
 *
 * 本模块只放控制器状态、寄存器序列、command/event ring 和 TRB 布局，
 * 不直接调用 syscall，也不访问硬件地址。MMIO、时钟和 DMA 页都由调用者
 * 通过回调或显式页描述注入；真实 BAR、IOVA 映射和 IRQ route 由平台提供。
 */

#define ONES_XHCI_PAGE_SIZE 4096u
#define ONES_XHCI_CORE_ROLE_COUNT 14u
#define ONES_XHCI_MAX_DEVICES 2u
#define ONES_XHCI_MAX_SCRATCHPAD 64u
#define ONES_XHCI_MAX_ROLES \
    (ONES_XHCI_CORE_ROLE_COUNT + 1u + ONES_XHCI_MAX_SCRATCHPAD)
#define ONES_XHCI_RING_TRBS 256u
#define ONES_XHCI_EVENT_RING_TRBS 256u
#define ONES_XHCI_COMMAND_USABLE_TRBS (ONES_XHCI_RING_TRBS - 1u)
#define ONES_XHCI_MAX_IOVA_LIMIT UINT64_C(0x100000000)

/* xHCI role 顺序与 Zero xhci-hid profile 的核心角色表一致。 */
enum {
    ONES_XHCI_ROLE_COMMAND_RING = 0,
    ONES_XHCI_ROLE_EVENT_RING,
    ONES_XHCI_ROLE_ERST,
    ONES_XHCI_ROLE_DCBAA,
    ONES_XHCI_ROLE_INPUT_CONTEXT,
    ONES_XHCI_ROLE_OUTPUT_CONTEXT,
    ONES_XHCI_ROLE_EP0_RING,
    ONES_XHCI_ROLE_EP0_DATA,
    ONES_XHCI_ROLE_EP1_RING,
    ONES_XHCI_ROLE_EP1_REPORT,
    /* 第二个 USB device 的 slot/context/endpoint 页。 */
    ONES_XHCI_ROLE_DEV1_OUTPUT_CONTEXT,
    ONES_XHCI_ROLE_DEV1_EP0_RING,
    ONES_XHCI_ROLE_DEV1_EP1_RING,
    ONES_XHCI_ROLE_DEV1_EP1_REPORT,
    ONES_XHCI_ROLE_SCRATCHPAD_ARRAY,
    ONES_XHCI_ROLE_SCRATCHPAD_FIRST,
};

/* 控制器寄存器偏移（相对 operational / runtime / doorbell 基址）。 */
#define ONES_XHCI_OP_USBCMD 0x00u
#define ONES_XHCI_OP_USBSTS 0x04u
#define ONES_XHCI_OP_PAGESIZE 0x08u
#define ONES_XHCI_OP_CRCR 0x18u
#define ONES_XHCI_OP_DCBAAP 0x30u
#define ONES_XHCI_OP_CONFIG 0x38u
#define ONES_XHCI_OP_PORTSC_BASE 0x400u
#define ONES_XHCI_PORT_STRIDE 0x10u

#define ONES_XHCI_PORTSC_CCS 0x00000001u
#define ONES_XHCI_PORTSC_PED 0x00000002u
#define ONES_XHCI_PORTSC_PR 0x00000010u
#define ONES_XHCI_PORTSC_PP 0x00000200u
#define ONES_XHCI_PORTSC_SPEED_SHIFT 10u
#define ONES_XHCI_PORTSC_SPEED_MASK 0x00003c00u
#define ONES_XHCI_PORTSC_PRC 0x00200000u
#define ONES_XHCI_PORTSC_CHANGE_MASK 0x00fe0000u

#define ONES_XHCI_RT_INTERRUPTER0 0x20u
#define ONES_XHCI_RT_IMAN 0x00u
#define ONES_XHCI_RT_IMOD 0x04u
#define ONES_XHCI_RT_ERSTSZ 0x08u
#define ONES_XHCI_RT_ERSTBA 0x10u
#define ONES_XHCI_RT_ERDP 0x18u

#define ONES_XHCI_USBCMD_RS 0x00000001u
#define ONES_XHCI_USBCMD_HCRST 0x00000002u
#define ONES_XHCI_USBCMD_INTE 0x00000004u

#define ONES_XHCI_USBSTS_HCH 0x00000001u
#define ONES_XHCI_USBSTS_HSE 0x00000004u
#define ONES_XHCI_USBSTS_EINT 0x00000008u
#define ONES_XHCI_USBSTS_CNR 0x00000800u
#define ONES_XHCI_USBSTS_HCE 0x00001000u

#define ONES_XHCI_IMAN_IP 0x00000001u
#define ONES_XHCI_IMAN_IE 0x00000002u
#define ONES_XHCI_ERDP_EHB 0x00000008u

#define ONES_XHCI_TRB_CYCLE 0x00000001u
#define ONES_XHCI_TRB_TYPE_LINK 6u
#define ONES_XHCI_TRB_TYPE_NORMAL 1u
#define ONES_XHCI_TRB_TYPE_ENABLE_SLOT 9u
#define ONES_XHCI_TRB_TYPE_DISABLE_SLOT 10u
#define ONES_XHCI_TRB_TYPE_ADDRESS_DEVICE 11u
#define ONES_XHCI_TRB_TYPE_CONFIGURE_ENDPOINT 12u
#define ONES_XHCI_TRB_TYPE_EVALUATE_CONTEXT 13u
#define ONES_XHCI_TRB_TYPE_SETUP_STAGE 2u
#define ONES_XHCI_TRB_TYPE_DATA_STAGE 3u
#define ONES_XHCI_TRB_TYPE_STATUS_STAGE 4u
#define ONES_XHCI_TRB_TYPE_TRANSFER_EVENT 32u
#define ONES_XHCI_TRB_TYPE_NOOP_COMMAND 23u
#define ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION 33u
#define ONES_XHCI_TRB_LINK_TC 0x00000002u
#define ONES_XHCI_TRB_IOC 0x00000020u
#define ONES_XHCI_TRB_IDT 0x00000040u
#define ONES_XHCI_TRB_DIR_IN 0x00010000u
#define ONES_XHCI_TRB_TYPE_SHIFT 10u
#define ONES_XHCI_TRB_TYPE_MASK 0x0000003fu

enum {
    ONES_XHCI_OK = 0,
    ONES_XHCI_ERR_ARGUMENT = -1,
    ONES_XHCI_ERR_IO = -2,
    ONES_XHCI_ERR_TIMEOUT = -3,
    ONES_XHCI_ERR_STATE = -4,
    ONES_XHCI_ERR_RANGE = -5,
    ONES_XHCI_ERR_FULL = -6,
    ONES_XHCI_ERR_EVENT = -7,
    ONES_XHCI_ERR_UNSUPPORTED = -8,
    ONES_XHCI_ERR_NO_DEVICE = -9,
    ONES_XHCI_ERR_STALL = -10,
};

typedef struct ones_xhci_mmio_ops {
    uint32_t (*read32)(void *context, uint32_t offset);
    uint64_t (*read64)(void *context, uint32_t offset);
    void (*write32)(void *context, uint32_t offset, uint32_t value);
    void (*write64)(void *context, uint32_t offset, uint64_t value);
    uint64_t (*now_ns)(void *context);
    /* 可选：等待时的 CPU relax；host 测试可以为空。 */
    void (*relax)(void *context);
    void *context;
} ones_xhci_mmio_ops_t;

typedef struct ones_xhci_dma_page {
    uint8_t *cpu;
    uint64_t dma;
} ones_xhci_dma_page_t;

typedef struct ones_xhci_caps {
    uint8_t caplength;
    uint16_t version;
    uint16_t max_slots;
    uint16_t max_interrupters;
    uint8_t max_ports;
    uint32_t hccparams1;
    uint32_t dboff;
    uint32_t rtsoff;
    uint8_t scratchpad_count;
} ones_xhci_caps_t;

typedef struct ones_xhci_config {
    const ones_xhci_mmio_ops_t *mmio;
    uint64_t bar0_length;
    uint64_t iova_limit;
    uint64_t timeout_ns;
    ones_xhci_dma_page_t roles[ONES_XHCI_MAX_ROLES];
    unsigned role_count;
    unsigned scratchpad_count;
    /*
     * 可选：阻塞等待一次平台中断计数变化（平台负责 ACK/rearm 语义）；
     * 返回 0 时更新 *out_sequence，负值表示超时或错误。host 测试可为空。
     */
    int (*wait_irq)(void *context, uint64_t deadline_ns, uint64_t *out_sequence);
    void *wait_irq_context;
} ones_xhci_config_t;

typedef struct ones_xhci_trb {
    uint32_t parameter_lo;
    uint32_t parameter_hi;
    uint32_t status;
    uint32_t control;
} __attribute__((aligned(16))) ones_xhci_trb_t;

typedef struct ones_xhci_ring_cursor {
    uint32_t index;
    uint8_t cycle;
} ones_xhci_ring_cursor_t;

typedef struct ones_xhci_device_state {
    ones_xhci_ring_cursor_t ep0_producer;
    ones_xhci_ring_cursor_t ep1_producer;
    uint8_t ep0_slot_id;
    uint8_t device_port;
    uint8_t device_speed;
    uint16_t ep0_max_packet;
    bool ep0_ready;
    bool ep1_ready;
} ones_xhci_device_state_t;

typedef struct ones_xhci_controller_core {
    ones_xhci_mmio_ops_t mmio;
    ones_xhci_caps_t caps;
    uint64_t bar0_length;
    uint64_t iova_limit;
    uint64_t timeout_ns;
    ones_xhci_dma_page_t roles[ONES_XHCI_MAX_ROLES];
    unsigned role_count;
    unsigned scratchpad_count;
    ones_xhci_ring_cursor_t command_producer;
    ones_xhci_ring_cursor_t event_consumer;
    uint32_t pending_commands;
    ones_xhci_device_state_t devices[ONES_XHCI_MAX_DEVICES];
    uint8_t active_device;
    int (*wait_irq)(void *context, uint64_t deadline_ns, uint64_t *out_sequence);
    void *wait_irq_context;
} ones_xhci_controller_core_t;

typedef struct ones_xhci_event {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
    uint8_t type;
    uint8_t cycle;
    uint8_t completion_code;
    uint8_t slot_id;
    uint8_t endpoint_id;
    uint32_t residual;
} ones_xhci_event_t;

typedef enum ones_xhci_state {
    ONES_XHCI_STATE_UNINITIALIZED = 0,
    ONES_XHCI_STATE_PREPARED,
    ONES_XHCI_STATE_RESET,
    ONES_XHCI_STATE_CONFIGURED,
    ONES_XHCI_STATE_RUNNING,
    ONES_XHCI_STATE_FAILED,
} ones_xhci_state_t;

typedef struct ones_xhci_controller {
    ones_xhci_controller_core_t core;
    ones_xhci_state_t state;
} ones_xhci_controller_t;

/* 读 capability 并验证基本布局；scratchpad_count > 64 时返回 UNSUPPORTED。 */
int ones_xhci_read_caps(const ones_xhci_mmio_ops_t *mmio,
        uint64_t bar0_length, ones_xhci_caps_t *out);

/*
 * 验证 DMA 页布局并在 CPU 侧建立 command/event ring、ERST、DCBAA 和
 * scratchpad pointer array 的初始内容。准备阶段不写控制器寄存器。
 */
int ones_xhci_prepare(ones_xhci_controller_t *controller,
        const ones_xhci_config_t *config);

/* 进行有界的 CNR/halt/reset 序列；失败后 controller 进入 FAILED。 */
int ones_xhci_reset(ones_xhci_controller_t *controller);

/* 在 reset 后写入 CONFIG/DCBAA/CRCR/ERST/ERDP/IMAN；调用前应保持控制器停止。 */
int ones_xhci_program(ones_xhci_controller_t *controller);

/* 启动控制器并等待 HCH=0 且 CNR=0。 */
int ones_xhci_start(ones_xhci_controller_t *controller);

/* 停止控制器并等待 HCH=1；成功后仍保留已编程的 ring/context 配置。 */
int ones_xhci_stop(ones_xhci_controller_t *controller);

/* 向 command ring 写入一个 command TRB（control 不含 cycle 位）并敲 doorbell 0。 */
int ones_xhci_submit_command(ones_xhci_controller_t *controller,
        uint64_t parameter, uint32_t status, uint32_t control,
        uint64_t *out_trb_iova);

/* 向 command ring 写入 No-Op command 并敲 doorbell 0；返回该 TRB 的 IOVA。 */
int ones_xhci_submit_noop(ones_xhci_controller_t *controller,
        uint64_t *out_trb_iova);

/*
 * 从 event ring 取一个事件并推进 dequeue/ERDP。
 * 返回 1 表示取到事件，0 表示当前没有可消费事件，负值表示错误。
 */
int ones_xhci_poll_event(ones_xhci_controller_t *controller,
        ones_xhci_event_t *out_event);

/* 轮询直到取到事件或 deadline 到期；返回 1、0（deadline 到期前无事件）或负值。 */
int ones_xhci_wait_event(ones_xhci_controller_t *controller,
        uint64_t deadline_ns, ones_xhci_event_t *out_event);

/* 查询 root port 的 CCS；port 从 1 开始。 */
int ones_xhci_port_connected(ones_xhci_controller_t *controller,
        uint8_t port, bool *out_connected);

/* 对单个 root port 做有界 reset，成功返回 port speed（1=Full,2=Low,3=High,4=Super）。 */
int ones_xhci_port_reset(ones_xhci_controller_t *controller,
        uint8_t port, uint8_t *out_speed);

/* 提交 Enable Slot command，等待匹配的 command completion 并返回 slot id。 */
int ones_xhci_enable_slot(ones_xhci_controller_t *controller,
        uint8_t *out_slot_id);

/* 填写 Input Context/EP0 context 并提交 Address Device command。 */
int ones_xhci_address_device(ones_xhci_controller_t *controller,
        uint8_t slot_id, uint8_t port, uint8_t speed);
/* 选择后续 device 操作作用于哪个 device slot（默认 0）。 */
int ones_xhci_select_device(ones_xhci_controller_t *controller,
        uint8_t device_index);
/* Disable Slot command，用于探测非 HID 设备后释放 slot。 */
int ones_xhci_disable_slot(ones_xhci_controller_t *controller, uint8_t slot_id);

/*
 * 在 EP0 transfer ring 上提交一次 control transfer：
 * Setup Stage TD + 可选 Data Stage TD + Status Stage TD，数据阶段使用
 * ONES_XHCI_ROLE_EP0_DATA 页。wLength > PAGE_SIZE 返回 ARGUMENT。
 * completion code 1（Success）或 13（Short Packet）视为成功；Stall 返回 STALL。
 */
int ones_xhci_control_transfer(ones_xhci_controller_t *controller,
        uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
        uint16_t wIndex, uint16_t wLength);

/*
 * 为首个 HID profile 配置 EP1 interrupt IN（端点地址必须为 0x81，packet <= 64）。
 * 仅支持 USB2 Full/Low/High speed；提交 Configure Endpoint 并初始化 EP1 ring。
 */
int ones_xhci_configure_hid_ep1(ones_xhci_controller_t *controller,
        uint8_t slot_id, uint8_t endpoint_address, uint16_t max_packet,
        uint8_t interval_usb);

/*
 * 在 EP1 interrupt IN 上提交并等待单个 HID report（admission depth 1），
 * 数据写入 ONES_XHCI_ROLE_EP1_REPORT 页；length 必须为 1..64。
 */
int ones_xhci_ep1_interrupt_in(ones_xhci_controller_t *controller,
        uint16_t length);
/* 提交一次 EP1 interrupt IN 但不等待；用于同时poll多个 device。 */
int ones_xhci_submit_interrupt_in(ones_xhci_controller_t *controller,
        uint16_t length, uint64_t *out_trb_iova);
/* 复制当前 device 最近一次 EP1 report 到调用者缓冲。 */
int ones_xhci_copy_ep1_report(ones_xhci_controller_t *controller,
        uint8_t *out, uint16_t length);

/* 用 Evaluate Context（A1）校正 EP0 Max Packet Size；值必须与 current speed 匹配。 */
int ones_xhci_set_ep0_max_packet(ones_xhci_controller_t *controller,
        uint16_t max_packet);

/* 常见 USB 标准/ HID 控制请求包装；数据仍落在 EP0_DATA 页。 */
int ones_xhci_get_descriptor(ones_xhci_controller_t *controller,
        uint8_t descriptor_type, uint8_t descriptor_index,
        uint16_t language_id, uint16_t length);
int ones_xhci_set_configuration(ones_xhci_controller_t *controller,
        uint8_t configuration_value);
int ones_xhci_set_hid_idle(ones_xhci_controller_t *controller,
        uint8_t interface_number, uint8_t duration);
int ones_xhci_set_hid_protocol(ones_xhci_controller_t *controller,
        uint8_t interface_number, uint8_t protocol);

/*
 * 在已 address 的 slot 上走完 HID 枚举：读/校验 device descriptor、必要时
 * Evaluate Context 校正 EP0 MPS、读完整 configuration descriptor、SET_CONFIGURATION、
 * SET_PROTOCOL(boot)/SET_IDLE、读取 Report Descriptor，最后 Configure Endpoint EP1 IN。
 * 调用前 controller 必须 RUNNING 且 EP0 已 address。
 */
int ones_xhci_enumerate_hid(ones_xhci_controller_t *controller,
        ones_usb_device_desc_t *out_device, ones_usb_hid_info_t *out_hid);

/* 读取一次 EP1 boot report 并用 boot keyboard/mouse 规则解码。 */
int ones_xhci_read_boot_keyboard(ones_xhci_controller_t *controller,
        ones_usb_boot_keyboard_t *out);
int ones_xhci_read_boot_mouse(ones_xhci_controller_t *controller,
        ones_usb_boot_mouse_t *out);
