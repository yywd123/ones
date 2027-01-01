#include "igfx_gen9_rcs.h"

#include <stddef.h>

static inline void rcs_fence(void)
{
    __asm__ volatile("sfence" ::: "memory");
}

/* 写请求位并等 ack bit0；返回 0 成功，-1 超时（ack_io 留最后一次读值）。 */
static int rcs_fw_get(const igfx_mmio_t *mmio, uint32_t set_reg,
        uint32_t ack_reg, uint32_t *ack_out)
{
    igfx_mmio_write32(mmio, set_reg, IGFX_GEN9_FW_REQ);
    uint32_t last = 0u;
    for (uint32_t i = 0; i < 200000u; i++) {
        last = igfx_mmio_read32(mmio, ack_reg);
        if ((last & 1u) != 0u && last != 0xffffffffu) {
            if (ack_out)
                *ack_out = last;
            return 0;
        }
    }
    if (ack_out)
        *ack_out = last;
    return -1;
}

static void rcs_fw_put(const igfx_mmio_t *mmio, uint32_t set_reg)
{
    igfx_mmio_write32(mmio, set_reg, IGFX_GEN9_FW_REL);
}

int igfx_gen9_rcs_open(igfx_gen9_rcs_t *rcs,
        const igfx_gen9_display_t *display, uint64_t ring_gpa,
        uint32_t ring_phys, uint32_t ring_bytes)
{
    if (!rcs || !display || !display->mmio.base || !display->fb.base)
        return -1;
    if (ring_bytes < 0x1000u || (ring_bytes & (ring_bytes - 1u)) != 0u)
        return -2;
    if ((ring_phys & 0xfffu) != 0u || ring_phys >= display->ram_limit)
        return -3;
    if ((ring_gpa & 0xfffu) != 0u
            || ring_gpa + ring_bytes + 0x1000u > display->fb.length)
        return -4;

    *rcs = (igfx_gen9_rcs_t) {
        .mmio = &display->mmio,
        .ring = display->fb.base + ring_gpa,
        .ring_gpa = (uint32_t)ring_gpa,
        .ring_phys = ring_phys,
        .ring_bytes = ring_bytes,
    };

    /* GT 域 + render 域 forcewake：i915 gen9 同款（0xA188/0xA278，masked bit0）。 */
    if (rcs_fw_get(rcs->mmio, IGFX_GEN9_FW_GT, IGFX_GEN9_FW_ACK_GT,
                &rcs->fw_gt_ack) != 0)
        return -5;
    if (rcs_fw_get(rcs->mmio, IGFX_GEN9_FW_RENDER, IGFX_GEN9_FW_ACK_RENDER,
                &rcs->fw_render_ack) != 0) {
        rcs_fw_put(rcs->mmio, IGFX_GEN9_FW_GT);
        return -6;
    }
    rcs->forcewake = 1;

    rcs->saved_ctl = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_CTL);
    rcs->saved_start = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_START);
    rcs->saved_tail = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_TAIL);
    rcs->saved_head = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HEAD);

    /* 1) 停 ring：HEAD=TAIL、CTL=0、清 HEAD/TAIL/START，读 HEAD 做 ordering。 */
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_HEAD, rcs->saved_tail);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HEAD);
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_CTL, 0u);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_CTL);
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_START, 0u);
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_HEAD, 0u);
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_TAIL, 0u);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HEAD);

    /* 2) HWS 状态页用 ring 后一页（GGTT 偏移）。 */
    uint32_t hws_gpa = (uint32_t)ring_gpa + ring_bytes;
    volatile uint8_t *hws = display->fb.base + hws_gpa;
    for (uint32_t i = 0; i < 0x1000u; i++)
        hws[i] = 0;
    rcs_fence();
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_HWS_PGA, hws_gpa);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HWS_PGA);
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_HWSTAM, 0xffffffffu);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HWSTAM);

    /* 3) RING_START 是 GGTT 偏移（不是物理地址）；关掉 PPGTT 走 GGTT。 */
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_START, (uint32_t)ring_gpa);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_START);
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_MODE_GEN7,
        IGFX_GEN9_RCS_MODE_PPGTT_DISABLE);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_MODE_GEN7);

    /* 4) 先把 HEAD 唤醒到 0（首次写可能不生效，重试），TAIL=0，再使能 CTL。 */
    for (uint32_t i = 0; i < 500000u; i++) {
        igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_HEAD, 0u);
        if (igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HEAD) == 0u)
            break;
    }
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_TAIL, 0u);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_TAIL);
    uint32_t ctl = ((ring_bytes >> 12) - 1u) << 12 | 1u;
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_CTL, ctl);
    for (uint32_t i = 0; i < 500000u; i++) {
        if ((igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_CTL) & 1u) != 0u)
            break;
    }
    /* 5) 解除 STOP_RING。 */
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_MI_MODE_RING,
        IGFX_GEN9_RCS_MODE_STOP_RING_DISABLE);
    (void)igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_MI_MODE_RING);

    rcs->rb_ctl = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_CTL);
    rcs->rb_start = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_START);
    rcs->rb_tail = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_TAIL);
    rcs->rb_head = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HEAD);
    rcs->ready = 1;
    return 0;
}

void igfx_gen9_rcs_close(igfx_gen9_rcs_t *rcs)
{
    if (!rcs || !rcs->mmio)
        return;
    if (rcs->ready) {
        igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_CTL, 0u);
        rcs->ready = 0;
    }
    if (rcs->forcewake) {
        rcs_fw_put(rcs->mmio, IGFX_GEN9_FW_RENDER);
        rcs_fw_put(rcs->mmio, IGFX_GEN9_FW_GT);
        rcs->forcewake = 0;
    }
}

int igfx_gen9_rcs_submit(igfx_gen9_rcs_t *rcs, const uint32_t *words,
        uint32_t dwords, uint32_t spins)
{
    if (!rcs || !rcs->ready || !words || dwords == 0u
            || (dwords & 1u) != 0u)
        return -1;
    uint32_t bytes = dwords * 4u;
    uint32_t mask = rcs->ring_bytes - 1u;
    if (bytes > rcs->ring_bytes)
        return -2;
    if (rcs->tail + bytes > rcs->ring_bytes)
        return -4; /* probe 只做小流；回绕不在本切片内 */

    for (uint32_t i = 0; i < dwords; i++)
        *(volatile uint32_t *)(rcs->ring + rcs->tail + i * 4u) = words[i];
    rcs_fence();
    uint32_t tail = rcs->tail + bytes;
    igfx_mmio_write32(rcs->mmio, IGFX_GEN9_RCS_TAIL, tail);
    rcs_fence();

    uint32_t head = 0u;
    for (uint32_t spin = 0; spin < spins; spin++) {
        head = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_HEAD);
        if ((head & mask & ~7u) == (tail & mask & ~7u))
            break;
    }
    rcs->last_head = head;
    rcs->rb_tail = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_TAIL);
    rcs->rb_head = head;
    if ((head & mask & ~7u) != (tail & mask & ~7u))
        return -3;
    rcs->tail = tail;
    return 0;
}

/* 引擎挂死恢复：RING_RESET_CTL(0x20d0) 请求 → GEN6_GDRST(0x941c) 复位 render 域 → 取消请求。 */
int igfx_gen9_rcs_recover(igfx_gen9_rcs_t *rcs)
{
    if (!rcs || !rcs->mmio)
        return -1;
    const igfx_mmio_t *mmio = rcs->mmio;
    uint32_t r = igfx_mmio_read32(mmio, 0x20d0u);
    if ((r & 2u) == 0u) {
        igfx_mmio_write32(mmio, 0x20d0u, 0x00010001u);
        for (uint32_t i = 0; i < 200000u; i++) {
            r = igfx_mmio_read32(mmio, 0x20d0u);
            if ((r & 2u) != 0u)
                break;
        }
    }
    int ready = (r & 2u) != 0u;
    igfx_mmio_write32(mmio, 0x941cu, 2u);
    int done = 0;
    for (uint32_t i = 0; i < 200000u; i++) {
        if ((igfx_mmio_read32(mmio, 0x941cu) & 2u) == 0u) {
            done = 1;
            break;
        }
    }
    igfx_mmio_write32(mmio, 0x20d0u, 0x00010000u);
    for (volatile uint32_t i = 0; i < 100000u; i++)
        ;
    if (!ready)
        return -2;
    return done ? 0 : -3;
}

void igfx_gen9_rcs_sample(igfx_gen9_rcs_t *rcs)
{
    if (!rcs || !rcs->mmio)
        return;
    rcs->dbg_excc = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_EXCC);
    rcs->dbg_ipeir = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_IPEIR);
    rcs->dbg_ipehr = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_IPEHR);
    rcs->dbg_instps = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_INSTPS);
    rcs->dbg_acthd = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_ACTHD);
    rcs->dbg_dmafadd = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_DMAFADD);
    rcs->dbg_acthd_udw = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_ACTHD_UDW);
    rcs->dbg_instdone = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_INSTDONE);
    rcs->dbg_mi_mode = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_MI_MODE);
    rcs->dbg_eir = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_EIR);
    rcs->dbg_emr = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_EMR);
    rcs->dbg_esr = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_ESR);
    rcs->dbg_bbstate = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_BBSTATE);
    rcs->dbg_gpgpu_thr = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_GPGPU_THREADS_DISPATCHED);
    rcs->dbg_gpgpu_thr_udw = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_GPGPU_THREADS_DISPATCHED_UDW);
    rcs->dbg_fe_fsm2 = igfx_mmio_read32(rcs->mmio, IGFX_GEN9_RCS_FE_FSM2);
}
