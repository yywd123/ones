"""host 运行 userspace xHCI 控制器核心；只证明寄存器/ring 状态机与失败语义。

真实 BAR、DMA 页映射、VT-d 和 IRQ route 由平台接线，不在本测试里伪造为
 guest 证据。
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "xhci.h"
#include "xhci_desc.h"
#include <assert.h>
#include <string.h>

static uint8_t g_pages[ONES_XHCI_MAX_ROLES][ONES_XHCI_PAGE_SIZE]
    __attribute__((aligned(4096)));

typedef struct fake_mmio {
    uint32_t cap_header, hcsparams1, hcsparams2, hccparams1;
    uint32_t dboff, rtsoff;
    uint32_t usbcmd, usbsts, config, crcr_lo, crcr_hi, dcbaa_lo, dcbaa_hi;
    uint32_t erstsz, imod, iman, erstba_lo, erstba_hi, erdp_lo, erdp_hi;
    uint32_t doorbell;
    uint64_t now;
    int cnr_stuck, halt_stuck, start_stuck, reset_stuck, fail_hce;
    uint32_t cnr_polls, halt_delay, start_delay, reset_delay, reset_polls;
    int reset_pending;
    int hch_target, hch_polls; /* -1 无，0 清 HCH，1 置 HCH */
    unsigned usbcmd_writes, hcrst_writes, doorbell_writes;
    uint32_t usbcmd_history[16];
    /* fake controller 写 event ring 所需的 CPU 页信息。 */
    uint8_t *event_cpu, *command_cpu;
    uint64_t command_dma;
    uint32_t cmd_index, event_index;
    uint8_t cmd_cycle, event_cycle;
    uint32_t portsc;
    uint32_t port_reset_delay, port_reset_polls;
    int port_reset_stuck, port_reset_fail, port_reset_pending;
    uint8_t event_slot_id, event_completion_code;
    uint32_t transfer_event_trb;
    uint8_t transfer_completion_code;
    uint32_t transfer_residual;
    int no_transfer_event;
    uint32_t slot_doorbell_writes;
    int no_event;
    uint8_t *ep0_cpu, *ep0_data_cpu;
    uint64_t ep0_dma, ep0_data_dma;
    uint32_t ep0_next_setup_index;
    int auto_ep0_response;
    uint8_t device_desc[64], config_desc[256], report_desc[128];
    uint16_t device_desc_len, config_desc_len, report_desc_len;
    uint8_t *ep1_report_cpu;
    uint64_t ep1_report_dma;
    uint8_t ep1_report[64];
    uint16_t ep1_report_len;
} fake_mmio_t;

static void fake_apply_reset(fake_mmio_t *f)
{
    f->usbcmd = 0;
    f->usbsts = ONES_XHCI_USBSTS_HCH;
    f->config = 0;
    f->crcr_lo = f->crcr_hi = 0;
    f->dcbaa_lo = f->dcbaa_hi = 0;
    f->erstsz = f->imod = f->iman = 0;
    f->erstba_lo = f->erstba_hi = 0;
    f->erdp_lo = f->erdp_hi = 0;
    f->reset_pending = 0;
    f->reset_polls = 0;
    f->hch_target = -1;
    f->hch_polls = 0;
}

static void fake_init(fake_mmio_t *f, unsigned scratch)
{
    memset(f, 0, sizeof(*f));
    f->cap_header = (0x0100u << 16) | 0x40u;
    f->hcsparams1 = (8u << 24) | (16u << 8) | 64u;
    f->hcsparams2 = (((scratch >> 5) & 0x1fu) << 21)
        | ((scratch & 0x1fu) << 27);
    f->hccparams1 = 1u;
    f->dboff = 0x2000;
    f->rtsoff = 0x1000;
    f->usbsts = ONES_XHCI_USBSTS_HCH;
    f->hch_target = -1;
    f->cmd_cycle = 1;
    f->event_cycle = 1;
    f->portsc = ONES_XHCI_PORTSC_CCS | ONES_XHCI_PORTSC_PP
        | (3u << ONES_XHCI_PORTSC_SPEED_SHIFT);
    f->event_completion_code = 1;
    f->transfer_completion_code = 1;
}

static void fake_finish_port_reset(fake_mmio_t *f)
{
    f->port_reset_pending = 0;
    f->portsc &= ~ONES_XHCI_PORTSC_PR;
    if (f->port_reset_fail) {
        f->portsc &= ~ONES_XHCI_PORTSC_PED;
    } else {
        f->portsc &= ~0x1e0u; /* PLS = U0 */
        f->portsc |= ONES_XHCI_PORTSC_PED | ONES_XHCI_PORTSC_PRC;
    }
}

static void fake_generate_transfer_event(fake_mmio_t *f, uint8_t slot,
        uint8_t endpoint)
{
    if (!f->event_cpu || f->no_transfer_event)
        return;
    ones_xhci_trb_t *event =
        (ones_xhci_trb_t *)(f->event_cpu + f->event_index * 16u);
    event->parameter_lo = (uint32_t)f->transfer_event_trb;
    event->parameter_hi = (uint32_t)((uint64_t)f->transfer_event_trb >> 32);
    event->status = ((uint32_t)f->transfer_completion_code << 24)
        | (f->transfer_residual & 0xffffffu);
    event->control = (ONES_XHCI_TRB_TYPE_TRANSFER_EVENT << 10)
        | ((uint32_t)(endpoint & 0x1fu) << 16)
        | ((uint32_t)slot << 24)
        | f->event_cycle;
    f->event_index++;
    if (f->event_index == ONES_XHCI_EVENT_RING_TRBS) {
        f->event_index = 0;
        f->event_cycle ^= 1u;
    }
}

static void fake_handle_ep0_setup(fake_mmio_t *f, uint8_t slot)
{
    if (!f->ep0_cpu || !f->ep0_data_cpu)
        return;
    uint32_t idx = f->ep0_next_setup_index;
    ones_xhci_trb_t *ring = (ones_xhci_trb_t *)f->ep0_cpu;
    ones_xhci_trb_t *setup = &ring[idx];
    uint32_t lo = setup->parameter_lo;
    uint32_t hi = setup->parameter_hi;
    uint8_t bm = (uint8_t)(lo & 0xffu);
    uint8_t request = (uint8_t)((lo >> 8) & 0xffu);
    uint16_t value = (uint16_t)((lo >> 16) & 0xffffu);
    uint16_t wlen = (uint16_t)((hi >> 16) & 0xffffu);
    uint32_t total = wlen ? 3u : 2u;
    uint8_t code = 1;
    if (request == 6u && (bm & 0x80u) != 0) {
        uint8_t dtype = (uint8_t)(value >> 8);
        const uint8_t *source = NULL;
        uint16_t source_len = 0;
        if (dtype == 1u && f->device_desc_len) {
            source = f->device_desc;
            source_len = f->device_desc_len;
        } else if (dtype == 2u && f->config_desc_len) {
            source = f->config_desc;
            source_len = f->config_desc_len;
        } else if (dtype == 0x22u && f->report_desc_len) {
            source = f->report_desc;
            source_len = f->report_desc_len;
        }
        if (source) {
            uint16_t copy = source_len < wlen ? source_len : wlen;
            memcpy(f->ep0_data_cpu, source, copy);
            code = source_len < wlen ? 13u : 1u;
        } else {
            code = 6u;
        }
    }
    f->transfer_completion_code = code;
    f->transfer_event_trb = (uint32_t)(f->ep0_dma
        + (uint64_t)(idx + total - 1u) * 16u);
    f->ep0_next_setup_index = idx + total;
    (void)slot;
}

static uint32_t fake_port_read(fake_mmio_t *f)
{
    if ((f->portsc & ONES_XHCI_PORTSC_PR) && f->port_reset_pending) {
        if (f->port_reset_polls > 0) f->port_reset_polls--;
        if (f->port_reset_polls == 0) fake_finish_port_reset(f);
    }
    return f->portsc;
}

static void fake_generate_event(fake_mmio_t *f)
{
    if (!f->event_cpu || !f->command_cpu || f->no_event)
        return;
    if (f->cmd_index == ONES_XHCI_RING_TRBS - 1u) {
        f->cmd_index = 0;
        f->cmd_cycle ^= 1u;
    }
    uint64_t cmd_iova = f->command_dma + (uint64_t)f->cmd_index * 16u;
    ones_xhci_trb_t *event =
        (ones_xhci_trb_t *)(f->event_cpu + f->event_index * 16u);
    event->parameter_lo = (uint32_t)cmd_iova;
    event->parameter_hi = (uint32_t)(cmd_iova >> 32);
    event->status = (uint32_t)f->event_completion_code << 24;
    uint8_t event_slot = f->event_slot_id;
    if (event_slot == 0 && f->command_cpu) {
        ones_xhci_trb_t *cmd =
            (ones_xhci_trb_t *)(f->command_cpu + f->cmd_index * 16u);
        uint32_t ctrl = cmd->control;
        if (((ctrl >> 10) & 0x3fu) != ONES_XHCI_TRB_TYPE_ENABLE_SLOT)
            event_slot = (uint8_t)(ctrl >> 24);
    }
    event->control = (ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION << 10)
        | ((uint32_t)event_slot << 24)
        | f->event_cycle;
    f->event_slot_id = 0;
    f->event_completion_code = 1;
    f->cmd_index++;
    f->event_index++;
    if (f->event_index == ONES_XHCI_EVENT_RING_TRBS) {
        f->event_index = 0;
        f->event_cycle ^= 1u;
    }
}

static uint32_t fake_read32(void *context, uint32_t offset)
{
    fake_mmio_t *f = context;
    f->now += 1000u;
    if (offset >= 0x440u && offset < 0x4c0u && (offset & 0xfu) == 0)
        return fake_port_read(f);
    switch (offset) {
    case 0x00: return f->cap_header;
    case 0x04: return f->hcsparams1;
    case 0x08: return f->hcsparams2;
    case 0x10: return f->hccparams1;
    case 0x14: return f->dboff;
    case 0x18: return f->rtsoff;
    case 0x40:
        if (f->reset_pending) {
            if (f->reset_polls > 0) f->reset_polls--;
            if (f->reset_polls == 0) fake_apply_reset(f);
        }
        return f->usbcmd;
    case 0x44:
        if (f->usbsts & ONES_XHCI_USBSTS_CNR) {
            if (f->cnr_stuck) { /* 保持 CNR */ }
            else if (f->cnr_polls > 0) {
                f->cnr_polls--;
                if (f->cnr_polls == 0)
                    f->usbsts &= ~ONES_XHCI_USBSTS_CNR;
            } else {
                f->usbsts &= ~ONES_XHCI_USBSTS_CNR;
            }
        }
        if (f->hch_target == 0 && (f->usbsts & ONES_XHCI_USBSTS_HCH)) {
            if (f->hch_polls > 0) f->hch_polls--;
            if (f->hch_polls == 0) {
                f->usbsts &= ~ONES_XHCI_USBSTS_HCH;
                f->hch_target = -1;
            }
        } else if (f->hch_target == 1
                && !(f->usbsts & ONES_XHCI_USBSTS_HCH)) {
            if (f->hch_polls > 0) f->hch_polls--;
            if (f->hch_polls == 0) {
                f->usbsts |= ONES_XHCI_USBSTS_HCH;
                f->hch_target = -1;
            }
        }
        return f->usbsts;
    case 0x48: return 1u;
    case 0x78: return f->config;
    case 0x1020: return f->iman;
    case 0x1024: return f->imod;
    case 0x1028: return f->erstsz;
    case 0x1030: return f->erstba_lo;
    case 0x1034: return f->erstba_hi;
    case 0x1038: return f->erdp_lo;
    case 0x103c: return f->erdp_hi;
    default: return 0;
    }
}

static uint64_t fake_read64(void *context, uint32_t offset)
{
    fake_mmio_t *f = context;
    f->now += 1000u;
    switch (offset) {
    case 0x58: return (uint64_t)f->crcr_lo | ((uint64_t)f->crcr_hi << 32);
    case 0x70: return (uint64_t)f->dcbaa_lo | ((uint64_t)f->dcbaa_hi << 32);
    case 0x1030: return (uint64_t)f->erstba_lo
            | ((uint64_t)f->erstba_hi << 32);
    case 0x1038: return (uint64_t)f->erdp_lo
            | ((uint64_t)f->erdp_hi << 32);
    default: return 0;
    }
}

static void fake_write_common(fake_mmio_t *f, uint32_t offset,
        uint32_t value)
{
    switch (offset) {
    case 0x1020: f->iman = value; break;
    case 0x1024: f->imod = value; break;
    case 0x1028: f->erstsz = value; break;
    case 0x78: f->config = value; break;
    case 0x2000:
        f->doorbell = value;
        f->doorbell_writes++;
        fake_generate_event(f);
        break;
    default:
        if (offset >= f->dboff + 4u
                && offset < f->dboff + 4u * 65u
                && ((offset - f->dboff) & 3u) == 0) {
            uint8_t slot = (uint8_t)((offset - f->dboff) / 4u);
            uint8_t endpoint = (uint8_t)(value & 0x1fu);
            if (endpoint != 0) {
                f->slot_doorbell_writes++;
                if (endpoint == 1u && f->auto_ep0_response)
                    fake_handle_ep0_setup(f, slot);
                if (endpoint == 3u && f->ep1_report_cpu
                        && f->ep1_report_len != 0) {
                    uint16_t copy = f->ep1_report_len;
                    if (copy > 64u) copy = 64u;
                    memcpy(f->ep1_report_cpu, f->ep1_report, copy);
                }
                fake_generate_transfer_event(f, slot, endpoint);
            }
        }
        break;
    }
}

static void fake_write32(void *context, uint32_t offset, uint32_t value)
{
    fake_mmio_t *f = context;
    f->now += 1000u;
    if (offset >= 0x440u && offset < 0x4c0u && (offset & 0xfu) == 0) {
        if ((value & ONES_XHCI_PORTSC_PR) != 0) {
            f->portsc &= ~ONES_XHCI_PORTSC_PED;
            f->portsc |= ONES_XHCI_PORTSC_PR;
            if (!f->port_reset_stuck) {
                f->port_reset_pending = 1;
                f->port_reset_polls = f->port_reset_delay;
                if (f->port_reset_polls == 0)
                    fake_finish_port_reset(f);
            }
        } else {
            if ((value & ONES_XHCI_PORTSC_PRC) != 0)
                f->portsc &= ~ONES_XHCI_PORTSC_PRC;
            if ((value & ONES_XHCI_PORTSC_PP) != 0)
                f->portsc |= ONES_XHCI_PORTSC_PP;
        }
        return;
    }
    const uint32_t caplength = 0x40u;
    (void)caplength;
    if (offset != 0x40) {
        fake_write_common(f, offset, value);
        return;
    }
    f->usbcmd_writes++;
    if (f->usbcmd_writes <= 16)
        f->usbcmd_history[f->usbcmd_writes - 1] = value;
    uint32_t old = f->usbcmd;
    if (value & ONES_XHCI_USBCMD_HCRST) {
        f->hcrst_writes++;
        f->usbcmd = value;
        f->usbsts = (f->usbsts & ~ONES_XHCI_USBSTS_HCH)
            | ONES_XHCI_USBSTS_CNR;
        if (f->reset_stuck) return;
        f->reset_pending = 1;
        f->reset_polls = f->reset_delay;
        if (f->reset_polls == 0)
            fake_apply_reset(f);
        return;
    }
    f->usbcmd = value;
    if ((value & ONES_XHCI_USBCMD_RS) != 0
            && (old & ONES_XHCI_USBCMD_RS) == 0) {
        if (f->start_stuck) return;
        if (f->fail_hce) {
            f->usbsts |= ONES_XHCI_USBSTS_HCE;
            return;
        }
        f->hch_target = 0;
        f->hch_polls = f->start_delay;
        f->usbsts &= ~ONES_XHCI_USBSTS_CNR;
        if (f->hch_polls == 0) {
            f->usbsts &= ~ONES_XHCI_USBSTS_HCH;
            f->hch_target = -1;
        }
    } else if ((value & ONES_XHCI_USBCMD_RS) == 0
            && (old & ONES_XHCI_USBCMD_RS) != 0) {
        if (f->halt_stuck) return;
        f->hch_target = 1;
        f->hch_polls = f->halt_delay;
        if (f->hch_polls == 0) {
            f->usbsts |= ONES_XHCI_USBSTS_HCH;
            f->hch_target = -1;
        }
    }
    fake_write_common(f, offset, value);
}

static void fake_write64(void *context, uint32_t offset, uint64_t value)
{
    fake_mmio_t *f = context;
    f->now += 1000u;
    switch (offset) {
    case 0x58:
        f->crcr_lo = (uint32_t)value;
        f->crcr_hi = (uint32_t)(value >> 32);
        break;
    case 0x70:
        f->dcbaa_lo = (uint32_t)value;
        f->dcbaa_hi = (uint32_t)(value >> 32);
        break;
    case 0x1030:
        f->erstba_lo = (uint32_t)value;
        f->erstba_hi = (uint32_t)(value >> 32);
        break;
    case 0x1038:
        f->erdp_lo = (uint32_t)value;
        f->erdp_hi = (uint32_t)(value >> 32);
        break;
    default: break;
    }
}

static uint64_t fake_now(void *context)
{
    fake_mmio_t *f = context;
    f->now += 1000u;
    return f->now;
}

static ones_xhci_mmio_ops_t make_ops(fake_mmio_t *f)
{
    return (ones_xhci_mmio_ops_t) {
        .read32 = fake_read32,
        .read64 = fake_read64,
        .write32 = fake_write32,
        .write64 = fake_write64,
        .now_ns = fake_now,
        .context = f,
    };
}

static void make_config(ones_xhci_config_t *cfg, ones_xhci_mmio_ops_t *ops,
        fake_mmio_t *f, unsigned scratch)
{
    memset(g_pages, 0, sizeof(g_pages));
    fake_init(f, scratch);
    *ops = make_ops(f);
    unsigned count = ONES_XHCI_CORE_ROLE_COUNT;
    if (scratch) count += 1u + scratch;
    *cfg = (ones_xhci_config_t) {
        .mmio = ops,
        .bar0_length = 0x4000,
        .iova_limit = ONES_XHCI_MAX_IOVA_LIMIT,
        .timeout_ns = 1000000,
        .role_count = count,
        .scratchpad_count = scratch,
    };
    for (unsigned i = 0; i < count; i++) {
        cfg->roles[i].cpu = g_pages[i];
        cfg->roles[i].dma = 0x100000u + (uint64_t)i * 0x1000u;
    }
}

static void bind_fake_rings(fake_mmio_t *f,
        const ones_xhci_config_t *cfg)
{
    f->command_cpu = cfg->roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    f->command_dma = cfg->roles[ONES_XHCI_ROLE_COMMAND_RING].dma;
    f->event_cpu = cfg->roles[ONES_XHCI_ROLE_EVENT_RING].cpu;
    f->ep0_cpu = cfg->roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    f->ep0_dma = cfg->roles[ONES_XHCI_ROLE_EP0_RING].dma;
    f->ep0_data_cpu = cfg->roles[ONES_XHCI_ROLE_EP0_DATA].cpu;
    f->ep0_data_dma = cfg->roles[ONES_XHCI_ROLE_EP0_DATA].dma;
    f->ep1_report_cpu = cfg->roles[ONES_XHCI_ROLE_EP1_REPORT].cpu;
    f->ep1_report_dma = cfg->roles[ONES_XHCI_ROLE_EP1_REPORT].dma;
    f->cmd_index = 0;
    f->cmd_cycle = 1;
    f->event_index = 0;
    f->event_cycle = 1;
}

static int bring_up(ones_xhci_controller_t *c, fake_mmio_t *f,
        ones_xhci_config_t *cfg, ones_xhci_mmio_ops_t *ops)
{
    make_config(cfg, ops, f, 0);
    int ret = ones_xhci_prepare(c, cfg);
    if (ret != 0) return ret;
    bind_fake_rings(f, cfg);
    ret = ones_xhci_reset(c);
    if (ret != 0) return ret;
    ret = ones_xhci_program(c);
    if (ret != 0) return ret;
    return ones_xhci_start(c);
}

static int bring_up_device_speed(ones_xhci_controller_t *c, fake_mmio_t *f,
        ones_xhci_config_t *cfg, ones_xhci_mmio_ops_t *ops, uint8_t speed)
{
    int ret = bring_up(c, f, cfg, ops);
    if (ret != 0) return ret;
    f->event_slot_id = 1;
    uint8_t slot = 0;
    ret = ones_xhci_enable_slot(c, &slot);
    if (ret != 0 || slot != 1) return ret != 0 ? ret : ONES_XHCI_ERR_EVENT;
    f->event_slot_id = 1;
    return ones_xhci_address_device(c, 1, 1, speed);
}

static int bring_up_device(ones_xhci_controller_t *c, fake_mmio_t *f,
        ones_xhci_config_t *cfg, ones_xhci_mmio_ops_t *ops)
{
    return bring_up_device_speed(c, f, cfg, ops, 3);
}

static void test_read_caps(void)
{
    fake_mmio_t f;
    fake_init(&f, 0);
    ones_xhci_mmio_ops_t ops = make_ops(&f);
    ones_xhci_caps_t caps;
    assert(ones_xhci_read_caps(&ops, 0x4000, &caps) == 0);
    assert(caps.caplength == 0x40 && caps.version == 0x0100);
    assert(caps.max_slots == 64 && caps.max_interrupters == 16
        && caps.max_ports == 8);
    assert(caps.dboff == 0x2000 && caps.rtsoff == 0x1000);
    assert(caps.scratchpad_count == 0);
    assert(ones_xhci_read_caps(&ops, 0x100, &caps) == ONES_XHCI_ERR_RANGE);
    f.hccparams1 = 0;
    assert(ones_xhci_read_caps(&ops, 0x4000, &caps)
        == ONES_XHCI_ERR_UNSUPPORTED);
    f.hccparams1 = 1u | 4u;
    assert(ones_xhci_read_caps(&ops, 0x4000, &caps)
        == ONES_XHCI_ERR_UNSUPPORTED);
    f.hccparams1 = 1;
    f.cap_header = (0x0200u << 16) | 0x40u;
    assert(ones_xhci_read_caps(&ops, 0x4000, &caps)
        == ONES_XHCI_ERR_UNSUPPORTED);
    fake_init(&f, 65);
    ops = make_ops(&f);
    assert(ones_xhci_read_caps(&ops, 0x4000, &caps)
        == ONES_XHCI_ERR_UNSUPPORTED);
    fake_init(&f, 64);
    ops = make_ops(&f);
    assert(ones_xhci_read_caps(&ops, 0x4000, &caps) == 0
        && caps.scratchpad_count == 64);
}

static void test_prepare_validation(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    make_config(&cfg, &ops, &f, 0);
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    assert(c.state == ONES_XHCI_STATE_PREPARED);
    ones_xhci_trb_t *cmd = (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(cmd[ONES_XHCI_RING_TRBS - 1].control
        == ((ONES_XHCI_TRB_TYPE_LINK << 10) | ONES_XHCI_TRB_LINK_TC
            | ONES_XHCI_TRB_CYCLE));
    assert(cmd[ONES_XHCI_RING_TRBS - 1].parameter_lo
        == (uint32_t)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].dma);
    uint8_t *erst = cfg.roles[ONES_XHCI_ROLE_ERST].cpu;
    uint64_t event_dma = cfg.roles[ONES_XHCI_ROLE_EVENT_RING].dma;
    for (unsigned i = 0; i < 8; i++)
        assert(erst[i] == (uint8_t)(event_dma >> (8 * i)));
    assert(erst[8] == 0x00 && erst[9] == 0x01);
    assert(ones_xhci_prepare(&c, NULL) == ONES_XHCI_ERR_ARGUMENT);
    cfg.roles[ONES_XHCI_ROLE_ERST].dma += 1;
    assert(ones_xhci_prepare(&c, &cfg) == ONES_XHCI_ERR_RANGE);
    cfg.roles[ONES_XHCI_ROLE_ERST].dma -= 1;
    cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].dma
        = cfg.roles[ONES_XHCI_ROLE_EVENT_RING].dma;
    assert(ones_xhci_prepare(&c, &cfg) == ONES_XHCI_ERR_RANGE);
    cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].dma
        = 0x100000u;
    cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu = NULL;
    assert(ones_xhci_prepare(&c, &cfg) == ONES_XHCI_ERR_ARGUMENT);
    cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu
        = g_pages[ONES_XHCI_ROLE_COMMAND_RING];
    cfg.role_count = ONES_XHCI_CORE_ROLE_COUNT - 1;
    assert(ones_xhci_prepare(&c, &cfg) == ONES_XHCI_ERR_ARGUMENT);

    /* scratchpad 精确角色集合。 */
    make_config(&cfg, &ops, &f, 2);
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    uint8_t *dcbaa = cfg.roles[ONES_XHCI_ROLE_DCBAA].cpu;
    uint8_t *array = cfg.roles[ONES_XHCI_ROLE_SCRATCHPAD_ARRAY].cpu;
    uint64_t array_dma = cfg.roles[ONES_XHCI_ROLE_SCRATCHPAD_ARRAY].dma;
    for (unsigned i = 0; i < 8; i++)
        assert(dcbaa[i] == (uint8_t)(array_dma >> (8 * i)));
    for (unsigned i = 0; i < 2; i++) {
        uint64_t page_dma = cfg.roles[ONES_XHCI_ROLE_SCRATCHPAD_FIRST + i].dma;
        for (unsigned b = 0; b < 8; b++)
            assert(array[i * 8 + b] == (uint8_t)(page_dma >> (8 * b)));
    }
    assert(array[16] == 0);
    make_config(&cfg, &ops, &f, 2);
    cfg.role_count = ONES_XHCI_CORE_ROLE_COUNT + 1u + 1u;
    assert(ones_xhci_prepare(&c, &cfg) == ONES_XHCI_ERR_ARGUMENT);
}

static void test_reset_sequences(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;

    /* 初始运行中且 CNR 延迟：必须先等待 CNR，再 halt，再 HCRST。 */
    make_config(&cfg, &ops, &f, 0);
    f.usbcmd = ONES_XHCI_USBCMD_RS;
    f.usbsts = ONES_XHCI_USBSTS_CNR;
    f.cnr_polls = 2;
    f.halt_delay = 2;
    f.reset_delay = 2;
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    assert(ones_xhci_reset(&c) == 0);
    assert(c.state == ONES_XHCI_STATE_RESET);
    assert(f.hcrst_writes == 1);
    assert(f.usbcmd_writes == 2);
    assert((f.usbcmd_history[0] & ONES_XHCI_USBCMD_RS) == 0);
    assert((f.usbcmd_history[1] & ONES_XHCI_USBCMD_HCRST) != 0);
    assert((f.usbsts & ONES_XHCI_USBSTS_HCH) != 0);

    /* CNR 卡住：不写 halt/reset。 */
    make_config(&cfg, &ops, &f, 0);
    f.usbcmd = ONES_XHCI_USBCMD_RS;
    f.usbsts = ONES_XHCI_USBSTS_CNR;
    f.cnr_stuck = 1;
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    assert(ones_xhci_reset(&c) == ONES_XHCI_ERR_TIMEOUT);
    assert(c.state == ONES_XHCI_STATE_FAILED);
    assert(f.usbcmd_writes == 0 && f.hcrst_writes == 0);

    /* HCH 不置位：halt 超时，不能进 HCRST。 */
    make_config(&cfg, &ops, &f, 0);
    f.usbcmd = ONES_XHCI_USBCMD_RS;
    f.usbsts = 0;
    f.halt_stuck = 1;
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    assert(ones_xhci_reset(&c) == ONES_XHCI_ERR_TIMEOUT);
    assert(c.state == ONES_XHCI_STATE_FAILED);
    assert(f.hcrst_writes == 0);

    /* HCRST 不清：超时。 */
    make_config(&cfg, &ops, &f, 0);
    f.usbsts = ONES_XHCI_USBSTS_HCH;
    f.reset_stuck = 1;
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    assert(ones_xhci_reset(&c) == ONES_XHCI_ERR_TIMEOUT);
    assert(c.state == ONES_XHCI_STATE_FAILED);
    assert(f.hcrst_writes == 1);
}

static void test_program_start_noop(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    make_config(&cfg, &ops, &f, 0);
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    bind_fake_rings(&f, &cfg);
    assert(ones_xhci_reset(&c) == 0);
    assert(ones_xhci_program(&c) == 0);
    assert(c.state == ONES_XHCI_STATE_CONFIGURED);
    assert(f.config == 64);
    assert(((uint64_t)f.dcbaa_lo | ((uint64_t)f.dcbaa_hi << 32))
        == cfg.roles[ONES_XHCI_ROLE_DCBAA].dma);
    assert(((uint64_t)f.crcr_lo | ((uint64_t)f.crcr_hi << 32))
        == (cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].dma | 1u));
    assert(f.erstsz == 1);
    assert(((uint64_t)f.erstba_lo | ((uint64_t)f.erstba_hi << 32))
        == cfg.roles[ONES_XHCI_ROLE_ERST].dma);
    assert(((uint64_t)f.erdp_lo | ((uint64_t)f.erdp_hi << 32))
        == (cfg.roles[ONES_XHCI_ROLE_EVENT_RING].dma | 8u));
    assert(f.imod == 0 && f.iman == (ONES_XHCI_IMAN_IE | ONES_XHCI_IMAN_IP));
    assert(ones_xhci_start(&c) == 0 && c.state == ONES_XHCI_STATE_RUNNING);
    assert((f.usbcmd & (ONES_XHCI_USBCMD_RS | ONES_XHCI_USBCMD_INTE))
        == (ONES_XHCI_USBCMD_RS | ONES_XHCI_USBCMD_INTE));

    uint64_t trb_iova = 0;
    assert(ones_xhci_submit_noop(&c, &trb_iova) == 0);
    assert(trb_iova == cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].dma);
    ones_xhci_trb_t *cmd = (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(cmd[0].control
        == ((ONES_XHCI_TRB_TYPE_NOOP_COMMAND << 10) | 1u));
    assert(f.doorbell_writes == 1 && f.doorbell == 0);
    ones_xhci_event_t event;
    assert(ones_xhci_poll_event(&c, &event) == 1);
    assert(event.type == ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION);
    assert(event.completion_code == 1 && event.cycle == 1);
    assert(event.parameter == trb_iova);
    assert(c.core.pending_commands == 0);
    assert(((uint64_t)f.erdp_lo | ((uint64_t)f.erdp_hi << 32))
        == (cfg.roles[ONES_XHCI_ROLE_EVENT_RING].dma + 16u + 8u));
    assert(ones_xhci_poll_event(&c, &event) == 0);

    assert(ones_xhci_stop(&c) == 0 && c.state == ONES_XHCI_STATE_CONFIGURED);
    assert((f.usbcmd & ONES_XHCI_USBCMD_RS) == 0);
    assert((f.usbsts & ONES_XHCI_USBSTS_HCH) != 0);
}

static void test_ring_wrap(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    uint64_t cmd_base = cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].dma;
    for (unsigned i = 0; i < 256; i++) {
        uint64_t iova = 0;
        assert(ones_xhci_submit_noop(&c, &iova) == 0);
        uint32_t index = i < 255u ? i : 0u;
        assert(iova == cmd_base + (uint64_t)index * 16u);
        ones_xhci_trb_t *cmd =
            (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
        assert(((cmd[index].control >> 10) & 0x3f) == ONES_XHCI_TRB_TYPE_NOOP_COMMAND);
        assert((cmd[index].control & ONES_XHCI_TRB_CYCLE)
            == (i < 255u ? 1u : 0u));
        ones_xhci_event_t event;
        assert(ones_xhci_poll_event(&c, &event) == 1);
        assert(event.type == ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION);
        assert(event.cycle == (i < 255u ? 1u : 1u));
    }
    ones_xhci_trb_t *cmd = (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert((cmd[ONES_XHCI_RING_TRBS - 1].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert(c.core.command_producer.index == 1
        && c.core.command_producer.cycle == 0);
    assert(c.core.event_consumer.index == 0
        && c.core.event_consumer.cycle == 0);
    assert(c.core.pending_commands == 0);
    uint64_t next = 0;
    assert(ones_xhci_submit_noop(&c, &next) == 0);
    assert(next == cmd_base + 16u);
    assert(((cmd[1].control) & ONES_XHCI_TRB_CYCLE) == 0u);
}

static void test_event_cycle_and_failures(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    ones_xhci_event_t event;
    assert(ones_xhci_poll_event(&c, &event) == 0);
    uint64_t erdp_before = ((uint64_t)f.erdp_lo | ((uint64_t)f.erdp_hi << 32));
    ones_xhci_trb_t *ev = (void *)cfg.roles[ONES_XHCI_ROLE_EVENT_RING].cpu;
    ev[0] = (ones_xhci_trb_t) {
        .parameter_lo = 0x1234, .status = 1u << 24,
        .control = (ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION << 10) | 0u,
    };
    assert(ones_xhci_poll_event(&c, &event) == 0);
    assert(((uint64_t)f.erdp_lo | ((uint64_t)f.erdp_hi << 32)) == erdp_before);
    ev[0].control = (ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION << 10) | 1u;
    assert(ones_xhci_poll_event(&c, &event) == 1);
    assert(event.parameter == 0x1234 && event.type
        == ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION);

    /* start 超时与 HCE 都进入 FAILED。 */
    make_config(&cfg, &ops, &f, 0);
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    bind_fake_rings(&f, &cfg);
    assert(ones_xhci_reset(&c) == 0 && ones_xhci_program(&c) == 0);
    f.start_stuck = 1;
    assert(ones_xhci_start(&c) == ONES_XHCI_ERR_TIMEOUT);
    assert(c.state == ONES_XHCI_STATE_FAILED);

    make_config(&cfg, &ops, &f, 0);
    assert(ones_xhci_prepare(&c, &cfg) == 0);
    bind_fake_rings(&f, &cfg);
    assert(ones_xhci_reset(&c) == 0 && ones_xhci_program(&c) == 0);
    f.fail_hce = 1;
    assert(ones_xhci_start(&c) == ONES_XHCI_ERR_IO);
    assert(c.state == ONES_XHCI_STATE_FAILED);

    /* stop 等待 HCH 超时。 */
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.halt_stuck = 1;
    assert(ones_xhci_stop(&c) == ONES_XHCI_ERR_TIMEOUT);
    assert(c.state == ONES_XHCI_STATE_FAILED);
}

static void test_port_and_slot(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    bool connected = false;
    uint8_t speed = 0;
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    assert(ones_xhci_port_connected(&c, 1, &connected) == 0 && connected);
    assert(ones_xhci_port_connected(&c, 0, &connected)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_port_reset(&c, 1, &speed) == 0 && speed == 3);
    assert((f.portsc & ONES_XHCI_PORTSC_PED) != 0);
    assert((f.portsc & ONES_XHCI_PORTSC_PR) == 0);
    assert((f.portsc & ONES_XHCI_PORTSC_PRC) == 0);

    f.portsc = 0;
    assert(ones_xhci_port_connected(&c, 1, &connected) == 0 && !connected);
    assert(ones_xhci_port_reset(&c, 1, &speed)
        == ONES_XHCI_ERR_NO_DEVICE);

    f.portsc = ONES_XHCI_PORTSC_CCS | ONES_XHCI_PORTSC_PP
        | (3u << ONES_XHCI_PORTSC_SPEED_SHIFT);
    f.port_reset_stuck = 1;
    assert(ones_xhci_port_reset(&c, 1, &speed) == ONES_XHCI_ERR_TIMEOUT);
    assert((f.portsc & ONES_XHCI_PORTSC_PR) != 0);

    f.portsc = ONES_XHCI_PORTSC_CCS | ONES_XHCI_PORTSC_PP
        | (3u << ONES_XHCI_PORTSC_SPEED_SHIFT);
    f.port_reset_stuck = 0;
    f.port_reset_fail = 1;
    assert(ones_xhci_port_reset(&c, 1, &speed) == ONES_XHCI_ERR_IO);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    uint8_t slot = 0;
    assert(ones_xhci_enable_slot(&c, &slot) == 0 && slot == 1);
    ones_xhci_trb_t *cmd = (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(((cmd[0].control >> 10) & 0x3f) == ONES_XHCI_TRB_TYPE_ENABLE_SLOT);
    assert((cmd[0].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert(c.core.pending_commands == 0);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.event_completion_code = 2;
    assert(ones_xhci_enable_slot(&c, &slot) == ONES_XHCI_ERR_IO);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    assert(ones_xhci_enable_slot(&c, &slot) == ONES_XHCI_ERR_EVENT);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.no_event = 1;
    assert(ones_xhci_enable_slot(&c, &slot) == ONES_XHCI_ERR_TIMEOUT);
}

static void test_address_device(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    uint8_t slot = 0;
    assert(ones_xhci_enable_slot(&c, &slot) == 0 && slot == 1);
    f.event_slot_id = 1;
    assert(ones_xhci_address_device(&c, 1, 1, 3) == 0);
    uint32_t *ic = (void *)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    assert(ic[0] == 0 && ic[1] == 3u);
    assert(ic[8] == ((1u << 27) | (3u << 20)));
    assert(ic[9] == (1u << 16));
    assert(ic[16] == 0);
    assert(ic[17] == ((64u << 16) | (3u << 1) | (4u << 3)));
    uint64_t ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    assert(ic[18] == (((uint32_t)ep0_dma & ~0xfu) | 1u));
    assert(ic[19] == (uint32_t)(ep0_dma >> 32));
    assert(ic[20] == 8u);
    uint64_t *dcbaa = (void *)cfg.roles[ONES_XHCI_ROLE_DCBAA].cpu;
    assert(dcbaa[1] == cfg.roles[ONES_XHCI_ROLE_OUTPUT_CONTEXT].dma);
    ones_xhci_trb_t *ring =
        (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    assert(ring[ONES_XHCI_RING_TRBS - 1].parameter_lo == (uint32_t)ep0_dma);
    assert(ring[ONES_XHCI_RING_TRBS - 1].control
        == ((ONES_XHCI_TRB_TYPE_LINK << 10) | ONES_XHCI_TRB_LINK_TC | 1u));
    ones_xhci_trb_t *cmd =
        (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(((cmd[1].control >> 10) & 0x3f)
        == ONES_XHCI_TRB_TYPE_ADDRESS_DEVICE);
    assert(((cmd[1].control >> 24) & 0xff) == 1);
    assert((cmd[1].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert(cmd[1].parameter_lo
        == (uint32_t)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma);
    assert(cmd[1].parameter_hi
        == (uint32_t)(cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma >> 32));
    assert(c.core.devices[0].ep0_ready && c.core.devices[0].ep0_slot_id == 1);
    assert(c.core.devices[0].ep0_producer.index == 0 && c.core.devices[0].ep0_producer.cycle == 1);
    assert(c.core.pending_commands == 0);

    assert(ones_xhci_address_device(&c, 0, 1, 3)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_address_device(&c, 1, 0, 3)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_address_device(&c, 1, 1, 0)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_address_device(&c, 1, 1, 5)
        == ONES_XHCI_ERR_ARGUMENT);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 2;
    assert(ones_xhci_address_device(&c, 1, 1, 3) == ONES_XHCI_ERR_EVENT);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    f.event_completion_code = 2;
    assert(ones_xhci_address_device(&c, 1, 1, 3) == ONES_XHCI_ERR_IO);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    f.no_event = 1;
    assert(ones_xhci_address_device(&c, 1, 1, 3)
        == ONES_XHCI_ERR_TIMEOUT);
}

static void test_control_transfer(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    uint64_t ep0_dma = 0;
    ones_xhci_trb_t *ring;

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 16u);
    assert(ones_xhci_control_transfer(&c, 0x00, 9, 1, 0, 0) == 0);
    assert(f.slot_doorbell_writes == 1);
    assert(ring[0].parameter_lo == ((9u << 8) | (1u << 16)));
    assert(ring[0].parameter_hi == 0 && ring[0].status == 8);
    assert(ring[0].control
        == ((ONES_XHCI_TRB_TYPE_SETUP_STAGE << 10)
            | ONES_XHCI_TRB_IDT | 1u));
    assert(ring[1].parameter_lo == 0 && ring[1].status == 0);
    assert(ring[1].control
        == ((ONES_XHCI_TRB_TYPE_STATUS_STAGE << 10)
            | ONES_XHCI_TRB_IOC | ONES_XHCI_TRB_DIR_IN | 1u));
    assert(ring[2].control == 0);
    assert(c.core.devices[0].ep0_producer.index == 2);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    uint8_t *data = cfg.roles[ONES_XHCI_ROLE_EP0_DATA].cpu;
    data[0] = 0xaa; data[17] = 0xbb;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 32u);
    assert(ones_xhci_control_transfer(&c, 0x80, 6, 0x0100, 0, 18) == 0);
    assert(data[0] == 0 && data[17] == 0);
    assert(((ring[0].control >> 16) & 3u) == 3u);
    assert(ring[1].parameter_lo
        == (uint32_t)cfg.roles[ONES_XHCI_ROLE_EP0_DATA].dma);
    assert(ring[1].status == 18u);
    assert(ring[1].control
        == ((ONES_XHCI_TRB_TYPE_DATA_STAGE << 10)
            | ONES_XHCI_TRB_DIR_IN | 1u));
    assert(ring[2].control
        == ((ONES_XHCI_TRB_TYPE_STATUS_STAGE << 10)
            | ONES_XHCI_TRB_IOC | 1u));

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    data = cfg.roles[ONES_XHCI_ROLE_EP0_DATA].cpu;
    data[0] = 0x5a;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 32u);
    assert(ones_xhci_control_transfer(&c, 0x21, 9, 0x0200, 0, 4) == 0);
    assert(data[0] == 0x5a);
    assert(((ring[0].control >> 16) & 3u) == 2u);
    assert(ring[1].control
        == ((ONES_XHCI_TRB_TYPE_DATA_STAGE << 10) | 1u));
    assert(ring[2].control
        == ((ONES_XHCI_TRB_TYPE_STATUS_STAGE << 10)
            | ONES_XHCI_TRB_IOC | ONES_XHCI_TRB_DIR_IN | 1u));

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 32u);
    f.transfer_completion_code = 13;
    assert(ones_xhci_control_transfer(&c, 0x80, 6, 0x0200, 0, 9) == 0);
    f.transfer_event_trb = (uint32_t)(ep0_dma + 80u);
    f.transfer_completion_code = 6;
    assert(ones_xhci_control_transfer(&c, 0x80, 6, 0x0200, 0, 9)
        == ONES_XHCI_ERR_STALL);
    f.transfer_event_trb = (uint32_t)(ep0_dma + 128u);
    f.transfer_completion_code = 4;
    assert(ones_xhci_control_transfer(&c, 0x80, 6, 0x0200, 0, 9)
        == ONES_XHCI_ERR_IO);
    assert(ones_xhci_control_transfer(&c, 0x80, 6, 0x0200, 0, 4097)
        == ONES_XHCI_ERR_ARGUMENT);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    c.core.devices[0].ep0_producer.index = 254; c.core.devices[0].ep0_producer.cycle = 1;
    f.transfer_event_trb = (uint32_t)ep0_dma;
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    assert(ones_xhci_control_transfer(&c, 0x00, 9, 1, 0, 0) == 0);
    assert((ring[254].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert((ring[255].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert(((ring[255].control >> 10) & 0x3f) == ONES_XHCI_TRB_TYPE_LINK);
    assert((ring[0].control & ONES_XHCI_TRB_CYCLE) == 0u);
    assert(c.core.devices[0].ep0_producer.index == 1);
    assert(c.core.devices[0].ep0_producer.cycle == 0);

    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    assert(ones_xhci_control_transfer(&c, 0x80, 6, 0x0100, 0, 18)
        == ONES_XHCI_ERR_STATE);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.no_transfer_event = 1;
    assert(ones_xhci_control_transfer(&c, 0x00, 9, 1, 0, 0)
        == ONES_XHCI_ERR_TIMEOUT);
}

static void test_configure_ep1(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 10) == 0);
    uint32_t *ic = (void *)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    assert(ic[0] == 0 && ic[1] == ((1u << 0) | (1u << 3)));
    assert(ic[8] == ((3u << 27) | (3u << 20)));
    assert(ic[9] == (1u << 16));
    uint32_t *ep1 = &ic[32];
    assert(ep1[0] == (9u << 16));
    assert(ep1[1] == ((8u << 16) | (7u << 3) | (3u << 1)));
    uint64_t ep1_dma = cfg.roles[ONES_XHCI_ROLE_EP1_RING].dma;
    assert(ep1[2] == (((uint32_t)ep1_dma & ~0xfu) | 1u));
    assert(ep1[3] == (uint32_t)(ep1_dma >> 32));
    assert(ep1[4] == ((8u << 16) | 8u));
    ones_xhci_trb_t *ring =
        (void *)cfg.roles[ONES_XHCI_ROLE_EP1_RING].cpu;
    assert(ring[ONES_XHCI_RING_TRBS - 1].parameter_lo == (uint32_t)ep1_dma);
    assert(ring[ONES_XHCI_RING_TRBS - 1].control
        == ((ONES_XHCI_TRB_TYPE_LINK << 10) | ONES_XHCI_TRB_LINK_TC | 1u));
    ones_xhci_trb_t *cmd =
        (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(((cmd[2].control >> 10) & 0x3f)
        == ONES_XHCI_TRB_TYPE_CONFIGURE_ENDPOINT);
    assert(((cmd[2].control >> 24) & 0xff) == 1);
    assert((cmd[2].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert(cmd[2].parameter_lo
        == (uint32_t)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma);
    assert(c.core.devices[0].ep1_ready && c.core.devices[0].ep0_ready);
    assert(c.core.devices[0].ep1_producer.index == 0 && c.core.devices[0].ep1_producer.cycle == 1);
    assert(c.core.pending_commands == 0);

    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x82, 8, 10)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 0, 10)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 65, 10)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_configure_hid_ep1(&c, 2, 0x81, 8, 10)
        == ONES_XHCI_ERR_STATE);
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 0)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 17)
        == ONES_XHCI_ERR_ARGUMENT);

    assert(bring_up_device_speed(&c, &f, &cfg, &ops, 1) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 8) == 0);
    ic = (void *)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    assert(ic[32] == (6u << 16));

    assert(bring_up_device_speed(&c, &f, &cfg, &ops, 4) == 0);
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 8)
        == ONES_XHCI_ERR_UNSUPPORTED);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    f.event_completion_code = 2;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 10)
        == ONES_XHCI_ERR_IO);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.no_event = 1;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 10)
        == ONES_XHCI_ERR_TIMEOUT);
}

static void test_ep1_report(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == ONES_XHCI_ERR_STATE);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 10) == 0);
    uint64_t ep1_dma = cfg.roles[ONES_XHCI_ROLE_EP1_RING].dma;
    ones_xhci_trb_t *ring =
        (void *)cfg.roles[ONES_XHCI_ROLE_EP1_RING].cpu;
    uint8_t *report = cfg.roles[ONES_XHCI_ROLE_EP1_REPORT].cpu;
    report[0] = 0xaa;
    report[8] = 0xbb;
    f.transfer_event_trb = (uint32_t)(ep1_dma + 0u);
    uint32_t doorbells = f.slot_doorbell_writes;
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == 0);
    assert(f.slot_doorbell_writes == doorbells + 1);
    assert(report[0] == 0 && report[8] == 0xbb);
    assert(ring[0].parameter_lo
        == (uint32_t)cfg.roles[ONES_XHCI_ROLE_EP1_REPORT].dma);
    assert(ring[0].parameter_hi
        == (uint32_t)(cfg.roles[ONES_XHCI_ROLE_EP1_REPORT].dma >> 32));
    assert(ring[0].status == 8u);
    assert(ring[0].control
        == ((ONES_XHCI_TRB_TYPE_NORMAL << 10)
            | ONES_XHCI_TRB_IOC | 1u));
    assert(c.core.devices[0].ep1_producer.index == 1);
    assert(ones_xhci_ep1_interrupt_in(&c, 0) == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_ep1_interrupt_in(&c, 65) == ONES_XHCI_ERR_ARGUMENT);

    f.transfer_completion_code = 13;
    f.transfer_event_trb = (uint32_t)(ep1_dma + 16u);
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == 0);
    f.transfer_completion_code = 6;
    f.transfer_event_trb = (uint32_t)(ep1_dma + 32u);
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == ONES_XHCI_ERR_STALL);
    f.transfer_completion_code = 4;
    f.transfer_event_trb = (uint32_t)(ep1_dma + 48u);
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == ONES_XHCI_ERR_IO);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 10) == 0);
    ep1_dma = cfg.roles[ONES_XHCI_ROLE_EP1_RING].dma;
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP1_RING].cpu;
    c.core.devices[0].ep1_producer.index = 255;
    c.core.devices[0].ep1_producer.cycle = 1;
    f.transfer_event_trb = (uint32_t)ep1_dma;
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == 0);
    assert((ring[255].control & ONES_XHCI_TRB_CYCLE) == 1u);
    assert(((ring[255].control >> 10) & 0x3f) == ONES_XHCI_TRB_TYPE_LINK);
    assert((ring[0].control & ONES_XHCI_TRB_CYCLE) == 0u);
    assert(c.core.devices[0].ep1_producer.index == 1);
    assert(c.core.devices[0].ep1_producer.cycle == 0);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_configure_hid_ep1(&c, 1, 0x81, 8, 10) == 0);
    f.no_transfer_event = 1;
    assert(ones_xhci_ep1_interrupt_in(&c, 8) == ONES_XHCI_ERR_TIMEOUT);
}

static void test_usb_descriptors(void)
{
    uint8_t dev[18] = {
        18, 1, 0x00, 0x02, 0, 0, 0, 8,
        0x27, 0x06, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1,
    };
    ones_usb_device_desc_t d;
    assert(ones_usb_parse_device_descriptor(dev, sizeof(dev), &d)
        == ONES_USB_OK);
    assert(d.bcdUSB == 0x0200 && d.bMaxPacketSize0 == 8);
    assert(d.idVendor == 0x0627 && d.idProduct == 0x0001);
    assert(d.bNumConfigurations == 1);
    assert(ones_usb_parse_device_descriptor(dev, 17, &d)
        == ONES_USB_ERR_FORMAT);
    dev[0] = 17;
    assert(ones_usb_parse_device_descriptor(dev, sizeof(dev), &d)
        == ONES_USB_ERR_FORMAT);
    dev[0] = 18; dev[7] = 7;
    assert(ones_usb_parse_device_descriptor(dev, sizeof(dev), &d)
        == ONES_USB_ERR_UNSUPPORTED);
    dev[7] = 8; dev[17] = 0;
    assert(ones_usb_parse_device_descriptor(dev, sizeof(dev), &d)
        == ONES_USB_ERR_UNSUPPORTED);
    assert(ones_usb_parse_device_descriptor(NULL, sizeof(dev), &d)
        == ONES_USB_ERR_ARGUMENT);

    uint8_t cfg[34] = {
        9, 2, 34, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 1, 3, 1, 1, 0,
        9, 0x21, 0x11, 0x01, 0, 1, 0x22, 63, 0,
        7, 5, 0x81, 3, 8, 0, 10,
    };
    ones_usb_hid_info_t info;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_OK);
    assert(info.configuration_value == 1 && info.interface_number == 0);
    assert(info.alternate_setting == 0 && info.interface_protocol == 1);
    assert(info.endpoint_address == 0x81 && info.max_packet == 8);
    assert(info.interval_usb == 10 && info.report_descriptor_length == 63);
    cfg[16] = 3;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_NOT_FOUND);
    cfg[16] = 1; cfg[15] = 0;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_NOT_FOUND);
    cfg[15] = 1;
    assert(ones_usb_find_hid_interface(cfg, 30, &info)
        == ONES_USB_ERR_FORMAT);
    cfg[0] = 8;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_FORMAT);
    cfg[0] = 9; cfg[4] = 0;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_UNSUPPORTED);
    cfg[4] = 1; cfg[5] = 0;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_UNSUPPORTED);
    cfg[5] = 1; cfg[31] = 65;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_UNSUPPORTED);
    cfg[31] = 8; cfg[33] = 0;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_UNSUPPORTED);
    cfg[33] = 10; cfg[29] = 0x82;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_UNSUPPORTED);
    cfg[29] = 0x81; cfg[31] = 3;
    cfg[30] = 2;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_NOT_FOUND);
    cfg[30] = 3; cfg[14] = 0;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_NOT_FOUND);
    cfg[14] = 3; cfg[24] = 0x23;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_NOT_FOUND);
    cfg[24] = 0x22; cfg[18] = 8;
    assert(ones_usb_find_hid_interface(cfg, sizeof(cfg), &info)
        == ONES_USB_ERR_FORMAT);

    uint8_t multi[43];
    memcpy(multi, cfg, sizeof(cfg));
    multi[18] = 9;
    multi[34] = 9; multi[35] = 4; multi[36] = 1; multi[37] = 0;
    multi[38] = 0; multi[39] = 3; multi[40] = 1; multi[41] = 1;
    multi[42] = 0;
    multi[2] = 43; multi[3] = 0;
    assert(ones_usb_find_hid_interface(multi, sizeof(multi), &info)
        == ONES_USB_OK);
    assert(info.interface_number == 0 && info.interface_protocol == 1);

    uint8_t kbd[8] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };
    ones_usb_boot_keyboard_t kb;
    assert(ones_usb_parse_boot_keyboard(kbd, sizeof(kbd), &kb)
        == ONES_USB_OK);
    assert(kb.modifiers == 0x02 && kb.keys[0] == 0x04 && kb.keys[5] == 0);
    kbd[1] = 1;
    assert(ones_usb_parse_boot_keyboard(kbd, sizeof(kbd), &kb)
        == ONES_USB_ERR_FORMAT);
    assert(ones_usb_parse_boot_keyboard(kbd, 7, &kb)
        == ONES_USB_ERR_FORMAT);

    uint8_t mouse[3] = { 0x05, 0xff, 0x02 };
    ones_usb_boot_mouse_t mo;
    assert(ones_usb_parse_boot_mouse(mouse, sizeof(mouse), &mo)
        == ONES_USB_OK);
    assert(mo.buttons == 5 && mo.x == -1 && mo.y == 2);
    mouse[0] = 0x08;
    assert(ones_usb_parse_boot_mouse(mouse, sizeof(mouse), &mo)
        == ONES_USB_ERR_FORMAT);
    assert(ones_usb_parse_boot_mouse(mouse, 2, &mo)
        == ONES_USB_ERR_FORMAT);
}

static void test_evaluate_and_requests(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up_device_speed(&c, &f, &cfg, &ops, 1) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_set_ep0_max_packet(&c, 8) == 0);
    uint32_t *ic = (void *)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    assert(ic[0] == 0 && ic[1] == (1u << 1));
    assert(ic[17] == ((8u << 16) | (3u << 1) | (4u << 3)));
    uint64_t ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    assert(ic[18] == (((uint32_t)ep0_dma & ~0xfu) | 1u));
    ones_xhci_trb_t *cmd =
        (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(((cmd[2].control >> 10) & 0x3f)
        == ONES_XHCI_TRB_TYPE_EVALUATE_CONTEXT);
    assert(((cmd[2].control >> 24) & 0xff) == 1);
    assert(cmd[2].parameter_lo
        == (uint32_t)cfg.roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma);
    assert(c.core.devices[0].ep0_max_packet == 8 && c.core.pending_commands == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_set_ep0_max_packet(&c, 16) == 0);
    f.event_slot_id = 1;
    assert(ones_xhci_set_ep0_max_packet(&c, 10)
        == ONES_XHCI_ERR_ARGUMENT);
    assert(ones_xhci_set_ep0_max_packet(&c, 512)
        == ONES_XHCI_ERR_ARGUMENT);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 32u);
    assert(ones_xhci_get_descriptor(&c, 1, 0, 0, 18) == 0);
    ones_xhci_trb_t *ring =
        (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    assert(ring[0].parameter_lo
        == (0x80u | (6u << 8) | (0x0100u << 16)));
    assert(ring[0].parameter_hi == (18u << 16));
    assert(((ring[0].control >> 16) & 3u) == 3u);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 16u);
    assert(ones_xhci_set_configuration(&c, 1) == 0);
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    assert(ring[0].parameter_lo == ((9u << 8) | (1u << 16)));
    assert(((ring[0].control >> 16) & 3u) == 0u);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 16u);
    assert(ones_xhci_set_hid_protocol(&c, 0, 1) == 0);
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    assert(ring[0].parameter_lo
        == (0x21u | (0x0bu << 8) | (1u << 16)));
    assert(ring[0].parameter_hi == 0);

    assert(bring_up_device(&c, &f, &cfg, &ops) == 0);
    ep0_dma = cfg.roles[ONES_XHCI_ROLE_EP0_RING].dma;
    f.transfer_event_trb = (uint32_t)(ep0_dma + 16u);
    assert(ones_xhci_set_hid_idle(&c, 0, 0) == 0);
    ring = (void *)cfg.roles[ONES_XHCI_ROLE_EP0_RING].cpu;
    assert(ring[0].parameter_lo == (0x21u | (0x0au << 8)));
}

static void test_enumerate_hid(void)
{
    ones_xhci_config_t cfg;
    ones_xhci_mmio_ops_t ops;
    fake_mmio_t f;
    ones_xhci_controller_t c;
    assert(bring_up(&c, &f, &cfg, &ops) == 0);
    ones_usb_device_desc_t dev_out;
    ones_usb_hid_info_t hid_out;
    assert(ones_xhci_enumerate_hid(&c, &dev_out, &hid_out)
        == ONES_XHCI_ERR_STATE);

    assert(bring_up_device_speed(&c, &f, &cfg, &ops, 1) == 0);
    uint8_t dev[18] = {
        18, 1, 0x00, 0x02, 0, 0, 0, 8,
        0x27, 0x06, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1,
    };
    uint8_t cfg_desc[34] = {
        9, 2, 34, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 1, 3, 1, 1, 0,
        9, 0x21, 0x11, 0x01, 0, 1, 0x22, 63, 0,
        7, 5, 0x81, 3, 8, 0, 10,
    };
    memcpy(f.device_desc, dev, sizeof(dev));
    f.device_desc_len = sizeof(dev);
    memcpy(f.config_desc, cfg_desc, sizeof(cfg_desc));
    f.config_desc_len = sizeof(cfg_desc);
    memset(f.report_desc, 0x05, 63);
    f.report_desc_len = 63;
    f.auto_ep0_response = 1;
    assert(ones_xhci_enumerate_hid(&c, &dev_out, &hid_out) == 0);
    assert(dev_out.idVendor == 0x0627 && dev_out.bMaxPacketSize0 == 8);
    assert(hid_out.configuration_value == 1
        && hid_out.interface_number == 0);
    assert(hid_out.endpoint_address == 0x81 && hid_out.max_packet == 8);
    assert(hid_out.interval_usb == 10
        && hid_out.report_descriptor_length == 63);
    assert(c.core.devices[0].ep0_max_packet == 8 && c.core.devices[0].ep1_ready);
    assert(f.ep0_next_setup_index == 18u);
    ones_xhci_trb_t *cmd =
        (void *)cfg.roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    assert(((cmd[2].control >> 10) & 0x3f)
        == ONES_XHCI_TRB_TYPE_EVALUATE_CONTEXT);
    assert(((cmd[3].control >> 10) & 0x3f)
        == ONES_XHCI_TRB_TYPE_CONFIGURE_ENDPOINT);

    uint8_t kbd_report[8] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };
    memcpy(f.ep1_report, kbd_report, sizeof(kbd_report));
    f.ep1_report_len = sizeof(kbd_report);
    f.transfer_completion_code = 1;
    f.transfer_event_trb =
        (uint32_t)cfg.roles[ONES_XHCI_ROLE_EP1_RING].dma;
    ones_usb_boot_keyboard_t kb;
    assert(ones_xhci_read_boot_keyboard(&c, &kb) == 0);
    assert(kb.modifiers == 0x02 && kb.keys[0] == 0x04);

    uint8_t mouse_report[3] = { 0x05, 0xff, 0x02 };
    memcpy(f.ep1_report, mouse_report, sizeof(mouse_report));
    f.ep1_report_len = sizeof(mouse_report);
    f.transfer_event_trb =
        (uint32_t)(cfg.roles[ONES_XHCI_ROLE_EP1_RING].dma + 16u);
    ones_usb_boot_mouse_t mo;
    assert(ones_xhci_read_boot_mouse(&c, &mo) == 0);
    assert(mo.buttons == 5 && mo.x == -1 && mo.y == 2);
}

int main(void)
{
    test_read_caps();
    test_prepare_validation();
    test_reset_sequences();
    test_program_start_noop();
    test_ring_wrap();
    test_event_cycle_and_failures();
    test_port_and_slot();
    test_address_device();
    test_control_transfer();
    test_configure_ep1();
    test_ep1_report();
    test_usb_descriptors();
    test_evaluate_and_requests();
    test_enumerate_hid();
    return 0;
}
'''

class XhciCoreTests(unittest.TestCase):
    def test_controller_core(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "harness.c").write_text(HARNESS)
            for compiler in ("gcc", "clang"):
                with self.subTest(compiler=compiler):
                    binary = root / ("xhci-" + compiler)
                    compiled = subprocess.run(
                        [compiler, "-std=c11", "-O1", "-Wall", "-Wextra",
                         "-Werror", "-fsanitize=undefined",
                         "-fno-sanitize-recover=all",
                         "-I" + str(ROOT / "drivers/usb/xhci/src"),
                         str(root / "harness.c"),
                         str(ROOT / "drivers/usb/xhci/src/xhci_controller.c"),
                         str(ROOT / "drivers/usb/xhci/src/xhci_desc.c"),
                         str(ROOT / "drivers/usb/xhci/src/xhci_enum.c"),
                         "-o", str(binary)],
                        capture_output=True, text=True)
                    self.assertEqual(compiled.returncode, 0,
                        compiled.stderr)
                    run = subprocess.run([str(binary)],
                        capture_output=True, text=True)
                    self.assertEqual(run.returncode, 0,
                        run.stdout + run.stderr)
