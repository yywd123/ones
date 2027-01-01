#pragma once

#include <stdint.h>

#include "igfx_gen9_display.h"

#define IGFX_GEN9_RCS_TAIL 0x2030u
#define IGFX_GEN9_RCS_HEAD 0x2034u
#define IGFX_GEN9_RCS_START 0x2038u
#define IGFX_GEN9_RCS_CTL 0x203cu
#define IGFX_GEN9_RCS_HWS_PGA 0x2080u
#define IGFX_GEN9_RCS_HWSTAM 0x2098u
#define IGFX_GEN9_RCS_MI_MODE_RING 0x209cu
#define IGFX_GEN9_RCS_MODE_GEN7 0x229cu
#define IGFX_GEN9_RCS_MODE_PPGTT_DISABLE 0x02000000u /* masked write: bit9=0 */
#define IGFX_GEN9_RCS_MODE_STOP_RING_DISABLE 0x01000000u /* masked write: bit8=0 */
/* gen8+ 引擎错误/状态寄存器（相对 RCS base 0x2000） */
#define IGFX_GEN9_RCS_EXCC 0x2028u
#define IGFX_GEN9_RCS_ACTHD_UDW 0x205cu
#define IGFX_GEN9_RCS_IPEIR 0x2064u
#define IGFX_GEN9_RCS_IPEHR 0x2068u
#define IGFX_GEN9_RCS_INSTDONE 0x206cu
#define IGFX_GEN9_RCS_INSTPS 0x2070u
#define IGFX_GEN9_RCS_ACTHD 0x2074u
#define IGFX_GEN9_RCS_DMAFADD 0x2078u
#define IGFX_GEN9_RCS_MI_MODE 0x209cu
#define IGFX_GEN9_RCS_EIR 0x20b0u
#define IGFX_GEN9_RCS_EMR 0x20b4u
#define IGFX_GEN9_RCS_ESR 0x20b8u
#define IGFX_GEN9_RCS_BBSTATE 0x2110u
#define IGFX_GEN9_GPGPU_THREADS_DISPATCHED 0x2290u
#define IGFX_GEN9_GPGPU_THREADS_DISPATCHED_UDW 0x2294u
#define IGFX_GEN9_RCS_FE_FSM2 0x22a4u

/* SKL forcewake：GT 域 0xA188/0x130044，render 域 0xA278/0x0D84。 */
#define IGFX_GEN9_FW_GT 0xA188u
#define IGFX_GEN9_FW_ACK_GT 0x130044u
#define IGFX_GEN9_FW_RENDER 0xA278u
#define IGFX_GEN9_FW_ACK_RENDER 0xD84u
#define IGFX_GEN9_FW_REQ 0x00010001u /* _MASKED_BIT_ENABLE(BIT0) */
#define IGFX_GEN9_FW_REL 0x00010000u /* _MASKED_BIT_DISABLE(BIT0) */

/*
 * legacy RCS ring（非 execlist）：命令流直接写进 ring，写 TAIL 启动，轮询 HEAD 追上。
 * open 先抢 forcewake（否则 GT 域的 MMIO 写被丢、读回 0），保存原寄存器值，
 * 再重编：全清 → START=物理基址 → CTL=大小编码。
 */
typedef struct igfx_gen9_rcs {
    const igfx_mmio_t *mmio;
    volatile uint8_t *ring;
    uint32_t ring_gpa;
    uint32_t ring_phys;
    uint32_t ring_bytes;
    uint32_t saved_ctl;
    uint32_t saved_start;
    uint32_t saved_tail;
    uint32_t saved_head;
    uint32_t fw_gt_ack;
    uint32_t fw_render_ack;
    uint32_t rb_ctl;
    uint32_t rb_start;
    uint32_t rb_tail;
    uint32_t rb_head;
    uint32_t tail;
    uint32_t last_head;
    uint32_t dbg_excc;
    uint32_t dbg_ipeir;
    uint32_t dbg_ipehr;
    uint32_t dbg_instps;
    uint32_t dbg_acthd;
    uint32_t dbg_dmafadd;
    uint32_t dbg_acthd_udw;
    uint32_t dbg_instdone;
    uint32_t dbg_mi_mode;
    uint32_t dbg_eir;
    uint32_t dbg_emr;
    uint32_t dbg_esr;
    uint32_t dbg_bbstate;
    uint32_t dbg_gpgpu_thr;
    uint32_t dbg_gpgpu_thr_udw;
    uint32_t dbg_fe_fsm2;
    int forcewake;
    int ready;
} igfx_gen9_rcs_t;

int igfx_gen9_rcs_open(igfx_gen9_rcs_t *rcs,
        const igfx_gen9_display_t *display, uint64_t ring_gpa,
        uint32_t ring_phys, uint32_t ring_bytes);
void igfx_gen9_rcs_close(igfx_gen9_rcs_t *rcs);
int igfx_gen9_rcs_submit(igfx_gen9_rcs_t *rcs, const uint32_t *words,
        uint32_t dwords, uint32_t spins);
void igfx_gen9_rcs_sample(igfx_gen9_rcs_t *rcs);
int igfx_gen9_rcs_recover(igfx_gen9_rcs_t *rcs);
