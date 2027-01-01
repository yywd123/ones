#include "xhci.h"

#define XHCI_CAP_HEADER 0x00u
#define XHCI_CAP_HCSPARAMS1 0x04u
#define XHCI_CAP_HCSPARAMS2 0x08u
#define XHCI_CAP_HCCPARAMS1 0x10u
#define XHCI_CAP_DBOFF 0x14u
#define XHCI_CAP_RTSOFF 0x18u

#define XHCI_ERST_ENTRY_SIZE 16u
#define XHCI_TRB_SIZE 16u

static void xhci_zero(void *pointer, size_t length)
{
    uint8_t *bytes = pointer;
    for (size_t i = 0; i < length; i++)
        bytes[i] = 0;
}

static int xhci_add_overflow_u64(uint64_t left, uint64_t right,
        uint64_t *out)
{
    if (left > UINT64_MAX - right)
        return 1;
    *out = left + right;
    return 0;
}

static uint64_t xhci_deadline(uint64_t now, uint64_t timeout)
{
    uint64_t deadline = 0;
    if (xhci_add_overflow_u64(now, timeout, &deadline) != 0)
        return UINT64_MAX;
    return deadline;
}

static bool xhci_time_reached(uint64_t now, uint64_t deadline)
{
    return (int64_t)(now - deadline) >= 0;
}

static bool xhci_ops_valid(const ones_xhci_mmio_ops_t *mmio)
{
    return mmio && mmio->read32 && mmio->read64 && mmio->write32
        && mmio->write64 && mmio->now_ns;
}

static void xhci_relax(const ones_xhci_mmio_ops_t *mmio)
{
    if (mmio->relax)
        mmio->relax(mmio->context);
}

static ones_xhci_device_state_t *xhci_active_device(
        ones_xhci_controller_core_t *core) {
    if (core->active_device >= ONES_XHCI_MAX_DEVICES)
        core->active_device = 0;
    return &core->devices[core->active_device];
}

static unsigned xhci_role_output_context(const ones_xhci_controller_core_t *core) {
    return core->active_device ? ONES_XHCI_ROLE_DEV1_OUTPUT_CONTEXT
        : ONES_XHCI_ROLE_OUTPUT_CONTEXT;
}
static unsigned xhci_role_ep0_ring(const ones_xhci_controller_core_t *core) {
    return core->active_device ? ONES_XHCI_ROLE_DEV1_EP0_RING
        : ONES_XHCI_ROLE_EP0_RING;
}
static unsigned xhci_role_ep1_ring(const ones_xhci_controller_core_t *core) {
    return core->active_device ? ONES_XHCI_ROLE_DEV1_EP1_RING
        : ONES_XHCI_ROLE_EP1_RING;
}
static unsigned xhci_role_ep1_report(const ones_xhci_controller_core_t *core) {
    return core->active_device ? ONES_XHCI_ROLE_DEV1_EP1_REPORT
        : ONES_XHCI_ROLE_EP1_REPORT;
}

static void xhci_sync(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static uint32_t xhci_cap_read32(const ones_xhci_mmio_ops_t *mmio,
        uint32_t offset)
{
    return mmio->read32(mmio->context, offset);
}

int ones_xhci_read_caps(const ones_xhci_mmio_ops_t *mmio,
        uint64_t bar0_length, ones_xhci_caps_t *out)
{
    if (!xhci_ops_valid(mmio) || !out || bar0_length == 0)
        return ONES_XHCI_ERR_ARGUMENT;

    uint32_t cap = xhci_cap_read32(mmio, XHCI_CAP_HEADER);
    uint32_t hcsparams1 = xhci_cap_read32(mmio, XHCI_CAP_HCSPARAMS1);
    uint32_t hcsparams2 = xhci_cap_read32(mmio, XHCI_CAP_HCSPARAMS2);
    uint32_t hccparams1 = xhci_cap_read32(mmio, XHCI_CAP_HCCPARAMS1);
    uint32_t dboff = xhci_cap_read32(mmio, XHCI_CAP_DBOFF);
    uint32_t rtsoff = xhci_cap_read32(mmio, XHCI_CAP_RTSOFF);

    uint8_t caplength = (uint8_t)(cap & 0xffu);
    uint16_t version = (uint16_t)((cap >> 16) & 0xffffu);
    if (caplength < 0x20u || (caplength & 0x3u) != 0
            || (version & 0xff00u) != 0x0100u)
        return ONES_XHCI_ERR_UNSUPPORTED;

    uint64_t op_end = 0;
    uint64_t rt_end = 0;
    uint64_t db_end = 0;
    if (xhci_add_overflow_u64(caplength, 0x3cu, &op_end) != 0
            || xhci_add_overflow_u64(rtsoff, 0x40u, &rt_end) != 0
            || xhci_add_overflow_u64(dboff, 4u, &db_end) != 0)
        return ONES_XHCI_ERR_RANGE;
    if ((dboff & 0x3u) != 0 || (rtsoff & 0x3u) != 0
            || op_end > bar0_length || rt_end > bar0_length
            || db_end > bar0_length)
        return ONES_XHCI_ERR_RANGE;

    uint16_t max_slots = (uint16_t)(hcsparams1 & 0xffu);
    uint16_t max_interrupters = (uint16_t)((hcsparams1 >> 8) & 0x7ffu);
    uint8_t max_ports = (uint8_t)((hcsparams1 >> 24) & 0xffu);
    if (max_slots == 0 || max_interrupters == 0 || max_ports == 0)
        return ONES_XHCI_ERR_UNSUPPORTED;
    /* xhci-hid profile 需要 64-bit addressing capability，且本切片只支持 32-byte context。 */
    if ((hccparams1 & 0x1u) == 0 || (hccparams1 & 0x4u) != 0)
        return ONES_XHCI_ERR_UNSUPPORTED;

    uint32_t scratch = (((hcsparams2 >> 16) & 0x3e0u)
        | ((hcsparams2 >> 27) & 0x1fu));
    if (scratch > ONES_XHCI_MAX_SCRATCHPAD)
        return ONES_XHCI_ERR_UNSUPPORTED;

    *out = (ones_xhci_caps_t) {
        .caplength = caplength,
        .version = version,
        .max_slots = max_slots,
        .max_interrupters = max_interrupters,
        .max_ports = max_ports,
        .hccparams1 = hccparams1,
        .dboff = dboff,
        .rtsoff = rtsoff,
        .scratchpad_count = (uint8_t)scratch,
    };
    return ONES_XHCI_OK;
}

static int xhci_validate_config(const ones_xhci_config_t *config,
        const ones_xhci_caps_t *caps)
{
    if (!config || !xhci_ops_valid(config->mmio) || config->timeout_ns == 0
            || config->bar0_length == 0 || config->iova_limit == 0
            || config->iova_limit > ONES_XHCI_MAX_IOVA_LIMIT)
        return ONES_XHCI_ERR_ARGUMENT;

    unsigned expected = ONES_XHCI_CORE_ROLE_COUNT;
    if (caps->scratchpad_count != 0)
        expected += 1u + caps->scratchpad_count;
    if (config->scratchpad_count != caps->scratchpad_count
            || config->role_count != expected
            || config->role_count > ONES_XHCI_MAX_ROLES)
        return ONES_XHCI_ERR_ARGUMENT;

    for (unsigned i = 0; i < config->role_count; i++) {
        const ones_xhci_dma_page_t *page = &config->roles[i];
        if (!page->cpu
                || ((uintptr_t)page->cpu & (ONES_XHCI_PAGE_SIZE - 1u)) != 0)
            return ONES_XHCI_ERR_ARGUMENT;
        if (page->dma == 0
                || (page->dma & (ONES_XHCI_PAGE_SIZE - 1u)) != 0)
            return ONES_XHCI_ERR_RANGE;
        uint64_t end = 0;
        if (xhci_add_overflow_u64(page->dma, ONES_XHCI_PAGE_SIZE, &end) != 0
                || end > config->iova_limit)
            return ONES_XHCI_ERR_RANGE;
    }
    for (unsigned i = 0; i < config->role_count; i++) {
        for (unsigned j = i + 1u; j < config->role_count; j++) {
            uint64_t a_begin = config->roles[i].dma;
            uint64_t a_end = a_begin + ONES_XHCI_PAGE_SIZE;
            uint64_t b_begin = config->roles[j].dma;
            uint64_t b_end = b_begin + ONES_XHCI_PAGE_SIZE;
            if (a_begin < b_end && b_begin < a_end)
                return ONES_XHCI_ERR_RANGE;
            uintptr_t ca = (uintptr_t)config->roles[i].cpu;
            uintptr_t cb = (uintptr_t)config->roles[j].cpu;
            if (ca < cb + ONES_XHCI_PAGE_SIZE
                    && cb < ca + ONES_XHCI_PAGE_SIZE)
                return ONES_XHCI_ERR_RANGE;
        }
    }
    return ONES_XHCI_OK;
}

static void xhci_init_rings(ones_xhci_controller_core_t *core)
{
    uint8_t *command = core->roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    uint8_t *event = core->roles[ONES_XHCI_ROLE_EVENT_RING].cpu;
    uint8_t *erst = core->roles[ONES_XHCI_ROLE_ERST].cpu;
    uint8_t *dcbaa = core->roles[ONES_XHCI_ROLE_DCBAA].cpu;

    xhci_zero(command, ONES_XHCI_PAGE_SIZE);
    ones_xhci_trb_t *command_trbs = (ones_xhci_trb_t *)command;
    uint64_t command_dma = core->roles[ONES_XHCI_ROLE_COMMAND_RING].dma;
    command_trbs[ONES_XHCI_RING_TRBS - 1u] = (ones_xhci_trb_t) {
        .parameter_lo = (uint32_t)command_dma,
        .parameter_hi = (uint32_t)(command_dma >> 32),
        .status = 0,
        .control = (ONES_XHCI_TRB_TYPE_LINK << ONES_XHCI_TRB_TYPE_SHIFT)
            | ONES_XHCI_TRB_LINK_TC | ONES_XHCI_TRB_CYCLE,
    };
    core->command_producer = (ones_xhci_ring_cursor_t) { .index = 0,
        .cycle = 1 };
    core->pending_commands = 0;

    xhci_zero(event, ONES_XHCI_PAGE_SIZE);
    core->event_consumer = (ones_xhci_ring_cursor_t) { .index = 0,
        .cycle = 1 };

    xhci_zero(erst, ONES_XHCI_PAGE_SIZE);
    uint8_t *erst_entry = erst;
    uint64_t event_dma = core->roles[ONES_XHCI_ROLE_EVENT_RING].dma;
    for (unsigned i = 0; i < 8u; i++)
        erst_entry[i] = (uint8_t)(event_dma >> (8u * i));
    for (unsigned i = 0; i < 4u; i++)
        erst_entry[8u + i] = (uint8_t)(ONES_XHCI_EVENT_RING_TRBS
            >> (8u * i));

    xhci_zero(dcbaa, ONES_XHCI_PAGE_SIZE);
    if (core->scratchpad_count != 0) {
        uint64_t array_dma =
            core->roles[ONES_XHCI_ROLE_SCRATCHPAD_ARRAY].dma;
        for (unsigned i = 0; i < 8u; i++)
            dcbaa[i] = (uint8_t)(array_dma >> (8u * i));
        uint8_t *array =
            core->roles[ONES_XHCI_ROLE_SCRATCHPAD_ARRAY].cpu;
        xhci_zero(array, ONES_XHCI_PAGE_SIZE);
        for (unsigned i = 0; i < core->scratchpad_count; i++) {
            uint64_t page_dma = core->roles[
                ONES_XHCI_ROLE_SCRATCHPAD_FIRST + i].dma;
            for (unsigned byte = 0; byte < 8u; byte++)
                array[i * 8u + byte] =
                    (uint8_t)(page_dma >> (8u * byte));
        }
    }
    xhci_sync();
}

int ones_xhci_prepare(ones_xhci_controller_t *controller,
        const ones_xhci_config_t *config)
{
    if (!controller || !config)
        return ONES_XHCI_ERR_ARGUMENT;
    ones_xhci_caps_t caps;
    int ret = ones_xhci_read_caps(config->mmio, config->bar0_length, &caps);
    if (ret != ONES_XHCI_OK)
        return ret;
    ret = xhci_validate_config(config, &caps);
    if (ret != ONES_XHCI_OK)
        return ret;

    xhci_zero(controller, sizeof(*controller));
    controller->core.mmio = *config->mmio;
    controller->core.caps = caps;
    controller->core.bar0_length = config->bar0_length;
    controller->core.iova_limit = config->iova_limit;
    controller->core.timeout_ns = config->timeout_ns;
    controller->core.role_count = config->role_count;
    controller->core.scratchpad_count = config->scratchpad_count;
    controller->core.wait_irq = config->wait_irq;
    controller->core.wait_irq_context = config->wait_irq_context;
    for (unsigned i = 0; i < config->role_count; i++)
        controller->core.roles[i] = config->roles[i];
    xhci_init_rings(&controller->core);
    controller->state = ONES_XHCI_STATE_PREPARED;
    return ONES_XHCI_OK;
}

static int xhci_wait_cnr_clear(ones_xhci_controller_core_t *core,
        uint64_t deadline)
{
    for (;;) {
        uint32_t status = core->mmio.read32(core->mmio.context,
            core->caps.caplength + ONES_XHCI_OP_USBSTS);
        if ((status & ONES_XHCI_USBSTS_CNR) == 0)
            return ONES_XHCI_OK;
        if (xhci_time_reached(core->mmio.now_ns(core->mmio.context),
                deadline))
            return ONES_XHCI_ERR_TIMEOUT;
        xhci_relax(&core->mmio);
    }
}

int ones_xhci_reset(ones_xhci_controller_t *controller)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_PREPARED)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    const ones_xhci_mmio_ops_t *mmio = &core->mmio;
    uint64_t deadline = xhci_deadline(mmio->now_ns(mmio->context),
        core->timeout_ns);

    int ret = xhci_wait_cnr_clear(core, deadline);
    if (ret != ONES_XHCI_OK) {
        controller->state = ONES_XHCI_STATE_FAILED;
        return ret;
    }

    uint32_t caplength = core->caps.caplength;
    uint32_t command = mmio->read32(mmio->context,
        caplength + ONES_XHCI_OP_USBCMD);
    uint32_t status = mmio->read32(mmio->context,
        caplength + ONES_XHCI_OP_USBSTS);
    if ((command & ONES_XHCI_USBCMD_RS) != 0
            || (status & ONES_XHCI_USBSTS_HCH) == 0) {
        mmio->write32(mmio->context, caplength + ONES_XHCI_OP_USBCMD,
            command & ~(ONES_XHCI_USBCMD_RS | ONES_XHCI_USBCMD_INTE));
        for (;;) {
            status = mmio->read32(mmio->context,
                caplength + ONES_XHCI_OP_USBSTS);
            if ((status & ONES_XHCI_USBSTS_HCH) != 0)
                break;
            if (xhci_time_reached(mmio->now_ns(mmio->context), deadline)) {
                controller->state = ONES_XHCI_STATE_FAILED;
                return ONES_XHCI_ERR_TIMEOUT;
            }
            xhci_relax(mmio);
        }
    }

    mmio->write32(mmio->context, caplength + ONES_XHCI_OP_USBCMD,
        ONES_XHCI_USBCMD_HCRST);
    for (;;) {
        command = mmio->read32(mmio->context,
            caplength + ONES_XHCI_OP_USBCMD);
        status = mmio->read32(mmio->context,
            caplength + ONES_XHCI_OP_USBSTS);
        if ((command & ONES_XHCI_USBCMD_HCRST) == 0
                && (status & ONES_XHCI_USBSTS_CNR) == 0)
            break;
        if (xhci_time_reached(mmio->now_ns(mmio->context), deadline)) {
            controller->state = ONES_XHCI_STATE_FAILED;
            return ONES_XHCI_ERR_TIMEOUT;
        }
        xhci_relax(mmio);
    }
    for (;;) {
        status = mmio->read32(mmio->context,
            caplength + ONES_XHCI_OP_USBSTS);
        if ((status & ONES_XHCI_USBSTS_HCH) != 0)
            break;
        if (xhci_time_reached(mmio->now_ns(mmio->context), deadline)) {
            controller->state = ONES_XHCI_STATE_FAILED;
            return ONES_XHCI_ERR_TIMEOUT;
        }
        xhci_relax(mmio);
    }
    controller->state = ONES_XHCI_STATE_RESET;
    return ONES_XHCI_OK;
}

int ones_xhci_program(ones_xhci_controller_t *controller)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RESET)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    const ones_xhci_mmio_ops_t *mmio = &core->mmio;
    uint32_t caplength = core->caps.caplength;
    uint32_t rt = core->caps.rtsoff + ONES_XHCI_RT_INTERRUPTER0;

    xhci_sync();
    mmio->write32(mmio->context, caplength + ONES_XHCI_OP_CONFIG,
        (uint32_t)(core->caps.max_slots & 0xffu));
    mmio->write64(mmio->context, caplength + ONES_XHCI_OP_DCBAAP,
        core->roles[ONES_XHCI_ROLE_DCBAA].dma);
    uint64_t command_dma = core->roles[ONES_XHCI_ROLE_COMMAND_RING].dma;
    mmio->write64(mmio->context, caplength + ONES_XHCI_OP_CRCR,
        command_dma | 1u);
    mmio->write32(mmio->context, rt + ONES_XHCI_RT_ERSTSZ, 1u);
    mmio->write64(mmio->context, rt + ONES_XHCI_RT_ERSTBA,
        core->roles[ONES_XHCI_ROLE_ERST].dma);
    uint64_t event_dma = core->roles[ONES_XHCI_ROLE_EVENT_RING].dma;
    mmio->write64(mmio->context, rt + ONES_XHCI_RT_ERDP,
        event_dma | ONES_XHCI_ERDP_EHB);
    mmio->write32(mmio->context, rt + ONES_XHCI_RT_IMOD, 0u);
    mmio->write32(mmio->context, rt + ONES_XHCI_RT_IMAN,
        ONES_XHCI_IMAN_IE | ONES_XHCI_IMAN_IP);
    xhci_sync();
    controller->state = ONES_XHCI_STATE_CONFIGURED;
    return ONES_XHCI_OK;
}

int ones_xhci_start(ones_xhci_controller_t *controller)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_CONFIGURED)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    const ones_xhci_mmio_ops_t *mmio = &core->mmio;
    uint32_t caplength = core->caps.caplength;
    uint64_t deadline = xhci_deadline(mmio->now_ns(mmio->context),
        core->timeout_ns);
    mmio->write32(mmio->context, caplength + ONES_XHCI_OP_USBCMD,
        ONES_XHCI_USBCMD_RS | ONES_XHCI_USBCMD_INTE);
    for (;;) {
        uint32_t status = mmio->read32(mmio->context,
            caplength + ONES_XHCI_OP_USBSTS);
        if ((status & ONES_XHCI_USBSTS_HCE) != 0) {
            controller->state = ONES_XHCI_STATE_FAILED;
            return ONES_XHCI_ERR_IO;
        }
        if ((status & ONES_XHCI_USBSTS_HCH) == 0
                && (status & ONES_XHCI_USBSTS_CNR) == 0) {
            controller->state = ONES_XHCI_STATE_RUNNING;
            return ONES_XHCI_OK;
        }
        if (xhci_time_reached(mmio->now_ns(mmio->context), deadline)) {
            controller->state = ONES_XHCI_STATE_FAILED;
            return ONES_XHCI_ERR_TIMEOUT;
        }
        xhci_relax(mmio);
    }
}

int ones_xhci_stop(ones_xhci_controller_t *controller)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    const ones_xhci_mmio_ops_t *mmio = &core->mmio;
    uint32_t caplength = core->caps.caplength;
    uint64_t deadline = xhci_deadline(mmio->now_ns(mmio->context),
        core->timeout_ns);
    uint32_t command = mmio->read32(mmio->context,
        caplength + ONES_XHCI_OP_USBCMD);
    mmio->write32(mmio->context, caplength + ONES_XHCI_OP_USBCMD,
        command & ~(ONES_XHCI_USBCMD_RS | ONES_XHCI_USBCMD_INTE));
    for (;;) {
        uint32_t status = mmio->read32(mmio->context,
            caplength + ONES_XHCI_OP_USBSTS);
        if ((status & ONES_XHCI_USBSTS_HCH) != 0) {
            controller->state = ONES_XHCI_STATE_CONFIGURED;
            return ONES_XHCI_OK;
        }
        if (xhci_time_reached(mmio->now_ns(mmio->context), deadline)) {
            controller->state = ONES_XHCI_STATE_FAILED;
            return ONES_XHCI_ERR_TIMEOUT;
        }
        xhci_relax(mmio);
    }
}

static void xhci_command_wrap_if_needed(ones_xhci_controller_core_t *core)
{
    if (core->command_producer.index != ONES_XHCI_RING_TRBS - 1u)
        return;
    ones_xhci_trb_t *command =
        (ones_xhci_trb_t *)core->roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    ones_xhci_trb_t *link = &command[ONES_XHCI_RING_TRBS - 1u];
    uint32_t control =
        (ONES_XHCI_TRB_TYPE_LINK << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_LINK_TC | core->command_producer.cycle;
    __atomic_store_n(&link->control, control, __ATOMIC_RELEASE);
    core->command_producer.index = 0;
    core->command_producer.cycle ^= 1u;
}

int ones_xhci_submit_command(ones_xhci_controller_t *controller,
        uint64_t parameter, uint32_t status, uint32_t control,
        uint64_t *out_trb_iova)
{
    if (!controller || !out_trb_iova)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    if ((control & ONES_XHCI_TRB_CYCLE) != 0
            || ((control >> ONES_XHCI_TRB_TYPE_SHIFT)
                & ONES_XHCI_TRB_TYPE_MASK) == 0)
        return ONES_XHCI_ERR_ARGUMENT;
    ones_xhci_controller_core_t *core = &controller->core;
    if (core->pending_commands >= ONES_XHCI_COMMAND_USABLE_TRBS)
        return ONES_XHCI_ERR_FULL;

    xhci_command_wrap_if_needed(core);
    uint32_t index = core->command_producer.index;
    ones_xhci_trb_t *command =
        (ones_xhci_trb_t *)core->roles[ONES_XHCI_ROLE_COMMAND_RING].cpu;
    ones_xhci_trb_t *trb = &command[index];
    uint64_t trb_iova =
        core->roles[ONES_XHCI_ROLE_COMMAND_RING].dma
        + (uint64_t)index * XHCI_TRB_SIZE;
    trb->parameter_lo = (uint32_t)parameter;
    trb->parameter_hi = (uint32_t)(parameter >> 32);
    trb->status = status;
    control |= core->command_producer.cycle;
    xhci_sync();
    __atomic_store_n(&trb->control, control, __ATOMIC_RELEASE);
    core->command_producer.index++;
    core->pending_commands++;
    xhci_sync();
    core->mmio.write32(core->mmio.context, core->caps.dboff, 0u);
    *out_trb_iova = trb_iova;
    return ONES_XHCI_OK;
}

int ones_xhci_submit_noop(ones_xhci_controller_t *controller,
        uint64_t *out_trb_iova)
{
    return ones_xhci_submit_command(controller, 0, 0,
        ONES_XHCI_TRB_TYPE_NOOP_COMMAND << ONES_XHCI_TRB_TYPE_SHIFT,
        out_trb_iova);
}

int ones_xhci_poll_event(ones_xhci_controller_t *controller,
        ones_xhci_event_t *out_event)
{
    if (!controller || !out_event)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    uint32_t index = core->event_consumer.index;
    ones_xhci_trb_t *event =
        (ones_xhci_trb_t *)core->roles[ONES_XHCI_ROLE_EVENT_RING].cpu;
    ones_xhci_trb_t *trb = &event[index];
    uint32_t control = __atomic_load_n(&trb->control, __ATOMIC_ACQUIRE);
    if ((control & ONES_XHCI_TRB_CYCLE) != core->event_consumer.cycle)
        return 0;

    uint64_t parameter = (uint64_t)trb->parameter_lo
        | ((uint64_t)trb->parameter_hi << 32);
    uint32_t status = trb->status;
    *out_event = (ones_xhci_event_t) {
        .parameter = parameter,
        .status = status,
        .control = control,
        .type = (uint8_t)((control >> ONES_XHCI_TRB_TYPE_SHIFT)
            & ONES_XHCI_TRB_TYPE_MASK),
        .cycle = (uint8_t)(control & ONES_XHCI_TRB_CYCLE),
        .completion_code = (uint8_t)(status >> 24),
        .slot_id = (uint8_t)(control >> 24),
        .endpoint_id = (uint8_t)((control >> 16) & 0x1fu),
        .residual = status & 0x00ffffffu,
    };
    index++;
    if (index == ONES_XHCI_EVENT_RING_TRBS) {
        index = 0;
        core->event_consumer.cycle ^= 1u;
    }
    core->event_consumer.index = index;
    uint64_t event_dma = core->roles[ONES_XHCI_ROLE_EVENT_RING].dma;
    uint32_t rt = core->caps.rtsoff + ONES_XHCI_RT_INTERRUPTER0;
    core->mmio.write64(core->mmio.context, rt + ONES_XHCI_RT_ERDP,
        (event_dma + (uint64_t)index * XHCI_TRB_SIZE)
        | ONES_XHCI_ERDP_EHB);
    if (out_event->type == ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION
            && core->pending_commands != 0)
        core->pending_commands--;
    return 1;
}

int ones_xhci_wait_event(ones_xhci_controller_t *controller,
        uint64_t deadline_ns, ones_xhci_event_t *out_event)
{
    if (!controller || !out_event)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    for (;;) {
        int ret = ones_xhci_poll_event(controller, out_event);
        if (ret != 0)
            return ret;
        if (xhci_time_reached(core->mmio.now_ns(core->mmio.context),
                deadline_ns))
            return 0;
        if (core->wait_irq) {
            uint64_t sequence = 0;
            int wait_ret = core->wait_irq(core->wait_irq_context,
                deadline_ns, &sequence);
            if (wait_ret == 0)
                continue;
            if (xhci_time_reached(core->mmio.now_ns(core->mmio.context),
                    deadline_ns))
                return 0;
            return ONES_XHCI_ERR_IO;
        }
        xhci_relax(&core->mmio);
    }
}

static int xhci_portsc_address(ones_xhci_controller_core_t *core,
        uint8_t port, uint32_t *out_address)
{
    if (port == 0 || port > core->caps.max_ports)
        return ONES_XHCI_ERR_ARGUMENT;
    *out_address = core->caps.caplength + ONES_XHCI_OP_PORTSC_BASE
        + (uint32_t)(port - 1u) * ONES_XHCI_PORT_STRIDE;
    return ONES_XHCI_OK;
}

int ones_xhci_port_connected(ones_xhci_controller_t *controller,
        uint8_t port, bool *out_connected)
{
    if (!controller || !out_connected)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    uint32_t address = 0;
    int ret = xhci_portsc_address(core, port, &address);
    if (ret != ONES_XHCI_OK)
        return ret;
    uint32_t portsc = core->mmio.read32(core->mmio.context, address);
    *out_connected = (portsc & ONES_XHCI_PORTSC_CCS) != 0;
    return ONES_XHCI_OK;
}

int ones_xhci_port_reset(ones_xhci_controller_t *controller,
        uint8_t port, uint8_t *out_speed)
{
    if (!controller || !out_speed)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    uint32_t address = 0;
    int ret = xhci_portsc_address(core, port, &address);
    if (ret != ONES_XHCI_OK)
        return ret;
    const ones_xhci_mmio_ops_t *mmio = &core->mmio;
    uint32_t portsc = mmio->read32(mmio->context, address);
    if ((portsc & ONES_XHCI_PORTSC_CCS) == 0)
        return ONES_XHCI_ERR_NO_DEVICE;
    /* 清掉 PLS 等 RW 状态，只写 PP，启动一次 reset。 */
    uint32_t reset_value = ONES_XHCI_PORTSC_PR | ONES_XHCI_PORTSC_PP;
    mmio->write32(mmio->context, address, reset_value);
    uint64_t deadline = xhci_deadline(mmio->now_ns(mmio->context),
        core->timeout_ns);
    for (;;) {
        portsc = mmio->read32(mmio->context, address);
        if ((portsc & ONES_XHCI_PORTSC_PR) == 0) {
            if ((portsc & ONES_XHCI_PORTSC_PED) == 0)
                return ONES_XHCI_ERR_IO;
            uint8_t speed = (uint8_t)((portsc
                & ONES_XHCI_PORTSC_SPEED_MASK) >> ONES_XHCI_PORTSC_SPEED_SHIFT);
            if (speed == 0)
                return ONES_XHCI_ERR_IO;
            /* 写 1 清 PRC，并回读确认 reset/change 位已落下。 */
            mmio->write32(mmio->context, address,
                (portsc & ~(ONES_XHCI_PORTSC_CHANGE_MASK
                    | ONES_XHCI_PORTSC_PED))
                | ONES_XHCI_PORTSC_PRC);
            portsc = mmio->read32(mmio->context, address);
            if ((portsc & ONES_XHCI_PORTSC_PR) != 0
                    || (portsc & ONES_XHCI_PORTSC_PED) == 0
                    || (portsc & ONES_XHCI_PORTSC_PRC) != 0)
                return ONES_XHCI_ERR_IO;
            *out_speed = speed;
            return ONES_XHCI_OK;
        }
        if (xhci_time_reached(mmio->now_ns(mmio->context), deadline))
            return ONES_XHCI_ERR_TIMEOUT;
        xhci_relax(mmio);
    }
}

static int xhci_wait_command_event(ones_xhci_controller_t *controller,
        uint64_t trb_iova, ones_xhci_event_t *out_event)
{
    ones_xhci_controller_core_t *core = &controller->core;
    uint64_t deadline = xhci_deadline(core->mmio.now_ns(core->mmio.context),
        core->timeout_ns);
    for (;;) {
        ones_xhci_event_t event;
        int ret = ones_xhci_wait_event(controller, deadline, &event);
        if (ret == 0)
            return ONES_XHCI_ERR_TIMEOUT;
        if (ret < 0)
            return ret;
        if (event.type != ONES_XHCI_TRB_TYPE_COMMAND_COMPLETION)
            continue;
        if (event.parameter != trb_iova)
            return ONES_XHCI_ERR_EVENT;
        if (event.completion_code != 1)
            return ONES_XHCI_ERR_IO;
        *out_event = event;
        return ONES_XHCI_OK;
    }
}

int ones_xhci_enable_slot(ones_xhci_controller_t *controller,
        uint8_t *out_slot_id)
{
    if (!controller || !out_slot_id)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    uint64_t trb_iova = 0;
    int ret = ones_xhci_submit_command(controller, 0, 0,
        ONES_XHCI_TRB_TYPE_ENABLE_SLOT << ONES_XHCI_TRB_TYPE_SHIFT,
        &trb_iova);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_event_t event;
    ret = xhci_wait_command_event(controller, trb_iova, &event);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (event.slot_id == 0 || event.slot_id > core->caps.max_slots)
        return ONES_XHCI_ERR_EVENT;
    *out_slot_id = event.slot_id;
    return ONES_XHCI_OK;
}

static uint16_t xhci_ep0_max_packet(uint8_t speed)
{
    switch (speed) {
    case 1: return 64; /* Full-Speed 初始假设 64，读取 device descriptor 后再校正。 */
    case 3: return 64;
    case 4: return 512;
    default: return 8; /* Low-Speed */
    }
}

int ones_xhci_select_device(ones_xhci_controller_t *controller,
        uint8_t device_index)
{
    if (!controller || device_index >= ONES_XHCI_MAX_DEVICES)
        return ONES_XHCI_ERR_ARGUMENT;
    controller->core.active_device = device_index;
    return ONES_XHCI_OK;
}

int ones_xhci_disable_slot(ones_xhci_controller_t *controller,
        uint8_t slot_id)
{
    if (!controller || slot_id == 0
            || slot_id > controller->core.caps.max_slots)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    uint64_t trb_iova = 0;
    int ret = ones_xhci_submit_command(controller, 0, 0,
        (ONES_XHCI_TRB_TYPE_DISABLE_SLOT << ONES_XHCI_TRB_TYPE_SHIFT)
        | ((uint32_t)slot_id << 24), &trb_iova);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_event_t event;
    ret = xhci_wait_command_event(controller, trb_iova, &event);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (event.slot_id != slot_id)
        return ONES_XHCI_ERR_EVENT;
    for (unsigned i = 0; i < ONES_XHCI_MAX_DEVICES; i++) {
        if (controller->core.devices[i].ep0_slot_id == slot_id) {
            controller->core.devices[i] = (ones_xhci_device_state_t){0};
        }
    }
    return ONES_XHCI_OK;
}

int ones_xhci_address_device(ones_xhci_controller_t *controller,
        uint8_t slot_id, uint8_t port, uint8_t speed)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    if (slot_id == 0 || slot_id > core->caps.max_slots
            || port == 0 || port > core->caps.max_ports
            || speed == 0 || speed > 4)
        return ONES_XHCI_ERR_ARGUMENT;
    if ((core->caps.hccparams1 & 0x4u) != 0)
        return ONES_XHCI_ERR_UNSUPPORTED;

    ones_xhci_device_state_t *dev = xhci_active_device(core);
    unsigned output_role = xhci_role_output_context(core);
    unsigned ep0_role = xhci_role_ep0_ring(core);
    uint8_t *input = core->roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    uint8_t *output = core->roles[output_role].cpu;
    uint8_t *ep0_ring = core->roles[ep0_role].cpu;
    if (!input || !output || !ep0_ring)
        return ONES_XHCI_ERR_ARGUMENT;
    uint64_t input_dma = core->roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma;
    uint64_t output_dma = core->roles[output_role].dma;
    uint64_t ep0_dma = core->roles[ep0_role].dma;
    if ((input_dma & 0xfffu) != 0 || (output_dma & 0xfffu) != 0
            || (ep0_dma & 0xfffu) != 0)
        return ONES_XHCI_ERR_ARGUMENT;

    xhci_zero(input, ONES_XHCI_PAGE_SIZE);
    xhci_zero(output, ONES_XHCI_PAGE_SIZE);
    xhci_zero(ep0_ring, ONES_XHCI_PAGE_SIZE);
    uint32_t *ic = (uint32_t *)input;
    ic[0] = 0; /* drop context flags */
    ic[1] = 3u; /* add Slot Context + EP0 Context */
    uint32_t *slot = &ic[8]; /* context index 1 at offset 32 */
    slot[0] = (1u << 27) | ((uint32_t)speed << 20);
    slot[1] = (uint32_t)port << 16;
    uint32_t *ep0 = &ic[16]; /* context index 2 at offset 64 */
    uint16_t mps = xhci_ep0_max_packet(speed);
    ep0[0] = 0;
    ep0[1] = ((uint32_t)mps << 16) | (3u << 1) | (4u << 3);
    ep0[2] = (uint32_t)(ep0_dma & ~UINT64_C(0xf)) | 1u;
    ep0[3] = (uint32_t)(ep0_dma >> 32);
    ep0[4] = 8u; /* Average TRB Length */

    ones_xhci_trb_t *ring = (ones_xhci_trb_t *)ep0_ring;
    ones_xhci_trb_t *link = &ring[ONES_XHCI_RING_TRBS - 1u];
    link->parameter_lo = (uint32_t)ep0_dma;
    link->parameter_hi = (uint32_t)(ep0_dma >> 32);
    link->status = 0;
    link->control = (ONES_XHCI_TRB_TYPE_LINK << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_LINK_TC | 1u; /* DCS=1 */

    __atomic_store_n(
        (uint64_t *)((uint8_t *)core->roles[ONES_XHCI_ROLE_DCBAA].cpu
            + (uint64_t)slot_id * 8u),
        output_dma, __ATOMIC_RELEASE);
    xhci_sync();

    uint64_t trb_iova = 0;
    uint32_t control = (ONES_XHCI_TRB_TYPE_ADDRESS_DEVICE
        << ONES_XHCI_TRB_TYPE_SHIFT) | ((uint32_t)slot_id << 24);
    int ret = ones_xhci_submit_command(controller, input_dma, 0, control,
        &trb_iova);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_event_t event;
    ret = xhci_wait_command_event(controller, trb_iova, &event);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (event.slot_id != slot_id)
        return ONES_XHCI_ERR_EVENT;
    dev->ep0_producer.index = 0;
    dev->ep0_producer.cycle = 1;
    dev->ep0_slot_id = slot_id;
    dev->device_port = port;
    dev->device_speed = speed;
    dev->ep0_max_packet = mps;
    dev->ep0_ready = true;
    dev->ep1_ready = false;
    return ONES_XHCI_OK;
}

static void xhci_ep0_wrap_if_needed(ones_xhci_controller_core_t *core)
{
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (dev->ep0_producer.index != ONES_XHCI_RING_TRBS - 1u)
        return;
    ones_xhci_trb_t *ring =
        (ones_xhci_trb_t *)core->roles[xhci_role_ep0_ring(core)].cpu;
    ones_xhci_trb_t *link = &ring[ONES_XHCI_RING_TRBS - 1u];
    uint32_t control =
        (ONES_XHCI_TRB_TYPE_LINK << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_LINK_TC | dev->ep0_producer.cycle;
    __atomic_store_n(&link->control, control, __ATOMIC_RELEASE);
    dev->ep0_producer.index = 0;
    dev->ep0_producer.cycle ^= 1u;
}

static void xhci_ep0_enqueue(ones_xhci_controller_core_t *core,
        uint64_t parameter, uint32_t status, uint32_t control,
        uint64_t *out_trb_iova)
{
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    xhci_ep0_wrap_if_needed(core);
    uint32_t index = dev->ep0_producer.index;
    unsigned ep0_role = xhci_role_ep0_ring(core);
    ones_xhci_trb_t *ring =
        (ones_xhci_trb_t *)core->roles[ep0_role].cpu;
    ones_xhci_trb_t *trb = &ring[index];
    trb->parameter_lo = (uint32_t)parameter;
    trb->parameter_hi = (uint32_t)(parameter >> 32);
    trb->status = status;
    control |= dev->ep0_producer.cycle;
    __atomic_store_n(&trb->control, control, __ATOMIC_RELEASE);
    dev->ep0_producer.index++;
    if (out_trb_iova) {
        *out_trb_iova = core->roles[ep0_role].dma
            + (uint64_t)index * XHCI_TRB_SIZE;
    }
}

int ones_xhci_control_transfer(ones_xhci_controller_t *controller,
        uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
        uint16_t wIndex, uint16_t wLength)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (!dev->ep0_ready || wLength > ONES_XHCI_PAGE_SIZE)
        return !dev->ep0_ready ? ONES_XHCI_ERR_STATE
            : ONES_XHCI_ERR_ARGUMENT;
    uint8_t *data = core->roles[ONES_XHCI_ROLE_EP0_DATA].cpu;
    uint64_t data_dma = core->roles[ONES_XHCI_ROLE_EP0_DATA].dma;
    if (!data && wLength != 0)
        return ONES_XHCI_ERR_ARGUMENT;
    if (wLength != 0 && (data_dma == 0 || (data_dma & 0xfffu) != 0))
        return ONES_XHCI_ERR_ARGUMENT;

    bool direction_in = (bmRequestType & 0x80u) != 0;
    if (direction_in && wLength != 0)
        xhci_zero(data, wLength);
    uint32_t trt = wLength == 0 ? 0u : (direction_in ? 3u : 2u);
    uint32_t setup_lo = (uint32_t)bmRequestType
        | ((uint32_t)bRequest << 8) | ((uint32_t)wValue << 16);
    uint32_t setup_hi = (uint32_t)wIndex | ((uint32_t)wLength << 16);
    uint64_t setup = (uint64_t)setup_lo | ((uint64_t)setup_hi << 32);
    xhci_ep0_enqueue(core, setup, 8u,
        (ONES_XHCI_TRB_TYPE_SETUP_STAGE << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_IDT | (trt << 16), NULL);
    if (wLength != 0) {
        xhci_ep0_enqueue(core, data_dma, wLength,
            (ONES_XHCI_TRB_TYPE_DATA_STAGE << ONES_XHCI_TRB_TYPE_SHIFT)
            | (direction_in ? ONES_XHCI_TRB_DIR_IN : 0u), NULL);
    }
    uint32_t status_dir = (!direction_in || wLength == 0)
        ? ONES_XHCI_TRB_DIR_IN : 0u;
    uint64_t status_trb_iova = 0;
    xhci_ep0_enqueue(core, 0, 0,
        (ONES_XHCI_TRB_TYPE_STATUS_STAGE << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_IOC | status_dir, &status_trb_iova);
    xhci_sync();
    core->mmio.write32(core->mmio.context,
        core->caps.dboff + (uint32_t)dev->ep0_slot_id * 4u, 1u);

    uint64_t deadline = xhci_deadline(core->mmio.now_ns(core->mmio.context),
        core->timeout_ns);
    for (;;) {
        ones_xhci_event_t event;
        int ret = ones_xhci_wait_event(controller, deadline, &event);
        if (ret == 0)
            return ONES_XHCI_ERR_TIMEOUT;
        if (ret < 0)
            return ret;
        if (event.type != ONES_XHCI_TRB_TYPE_TRANSFER_EVENT)
            continue;
        if (event.slot_id != dev->ep0_slot_id || event.endpoint_id != 1u)
            return ONES_XHCI_ERR_EVENT;
        if (event.parameter != status_trb_iova)
            return ONES_XHCI_ERR_EVENT;
        if (event.completion_code == 1u || event.completion_code == 13u)
            return ONES_XHCI_OK;
        if (event.completion_code == 6u)
            return ONES_XHCI_ERR_STALL;
        return ONES_XHCI_ERR_IO;
    }
}

static int xhci_ep1_interval(uint8_t speed, uint8_t interval_usb,
        uint8_t *out)
{
    if (interval_usb == 0)
        return ONES_XHCI_ERR_ARGUMENT;
    if (speed == 3) {
        if (interval_usb > 16)
            return ONES_XHCI_ERR_ARGUMENT;
        *out = (uint8_t)(interval_usb - 1u);
        return ONES_XHCI_OK;
    }
    if (speed == 1 || speed == 2) {
        uint8_t floor = 0;
        while (floor < 7 && (1u << (floor + 1u)) <= interval_usb)
            floor++;
        *out = (uint8_t)(floor + 3u);
        return ONES_XHCI_OK;
    }
    return ONES_XHCI_ERR_UNSUPPORTED;
}

int ones_xhci_configure_hid_ep1(ones_xhci_controller_t *controller,
        uint8_t slot_id, uint8_t endpoint_address, uint16_t max_packet,
        uint8_t interval_usb)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (!dev->ep0_ready || slot_id != dev->ep0_slot_id)
        return ONES_XHCI_ERR_STATE;
    if (endpoint_address != 0x81u || max_packet == 0
            || max_packet > 64u)
        return ONES_XHCI_ERR_ARGUMENT;
    uint8_t interval = 0;
    int ret = xhci_ep1_interval(dev->device_speed, interval_usb, &interval);
    if (ret != ONES_XHCI_OK)
        return ret;
    unsigned ep1_role = xhci_role_ep1_ring(core);
    uint8_t *input = core->roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    uint8_t *ep1_ring = core->roles[ep1_role].cpu;
    if (!input || !ep1_ring)
        return ONES_XHCI_ERR_ARGUMENT;
    uint64_t input_dma = core->roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma;
    uint64_t ep1_dma = core->roles[ep1_role].dma;
    if ((input_dma & 0xfffu) != 0 || (ep1_dma & 0xfffu) != 0)
        return ONES_XHCI_ERR_ARGUMENT;

    xhci_zero(input, ONES_XHCI_PAGE_SIZE);
    xhci_zero(ep1_ring, ONES_XHCI_PAGE_SIZE);
    uint32_t *ic = (uint32_t *)input;
    ic[0] = 0;
    ic[1] = (1u << 0) | (1u << 3); /* Slot Context + DCI 3 (EP1 IN) */
    uint32_t *slot = &ic[8];
    slot[0] = (3u << 27) | ((uint32_t)dev->device_speed << 20);
    slot[1] = (uint32_t)dev->device_port << 16;
    uint32_t *ep1 = &ic[32]; /* Input index 4 = DCI 3 (offset 128) */
    ep1[0] = (uint32_t)interval << 16;
    ep1[1] = ((uint32_t)max_packet << 16) | (7u << 3) | (3u << 1);
    ep1[2] = (uint32_t)(ep1_dma & ~UINT64_C(0xf)) | 1u;
    ep1[3] = (uint32_t)(ep1_dma >> 32);
    ep1[4] = ((uint32_t)max_packet << 16) | (uint32_t)max_packet;

    ones_xhci_trb_t *ring = (ones_xhci_trb_t *)ep1_ring;
    ones_xhci_trb_t *link = &ring[ONES_XHCI_RING_TRBS - 1u];
    link->parameter_lo = (uint32_t)ep1_dma;
    link->parameter_hi = (uint32_t)(ep1_dma >> 32);
    link->status = 0;
    link->control = (ONES_XHCI_TRB_TYPE_LINK << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_LINK_TC | 1u;
    xhci_sync();

    uint64_t trb_iova = 0;
    ret = ones_xhci_submit_command(controller, input_dma, 0,
        (ONES_XHCI_TRB_TYPE_CONFIGURE_ENDPOINT << ONES_XHCI_TRB_TYPE_SHIFT)
        | ((uint32_t)slot_id << 24), &trb_iova);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_event_t event;
    ret = xhci_wait_command_event(controller, trb_iova, &event);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (event.slot_id != slot_id)
        return ONES_XHCI_ERR_EVENT;
    dev->ep1_producer.index = 0;
    dev->ep1_producer.cycle = 1;
    dev->ep1_ready = true;
    return ONES_XHCI_OK;
}

static void xhci_ep1_wrap_if_needed(ones_xhci_controller_core_t *core)
{
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (dev->ep1_producer.index != ONES_XHCI_RING_TRBS - 1u)
        return;
    ones_xhci_trb_t *ring =
        (ones_xhci_trb_t *)core->roles[xhci_role_ep1_ring(core)].cpu;
    ones_xhci_trb_t *link = &ring[ONES_XHCI_RING_TRBS - 1u];
    uint32_t control =
        (ONES_XHCI_TRB_TYPE_LINK << ONES_XHCI_TRB_TYPE_SHIFT)
        | ONES_XHCI_TRB_LINK_TC | dev->ep1_producer.cycle;
    __atomic_store_n(&link->control, control, __ATOMIC_RELEASE);
    dev->ep1_producer.index = 0;
    dev->ep1_producer.cycle ^= 1u;
}

int ones_xhci_submit_interrupt_in(ones_xhci_controller_t *controller,
        uint16_t length, uint64_t *out_trb_iova)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (!dev->ep1_ready)
        return ONES_XHCI_ERR_STATE;
    if (length == 0 || length > 64u)
        return ONES_XHCI_ERR_ARGUMENT;
    unsigned report_role = xhci_role_ep1_report(core);
    uint8_t *report = core->roles[report_role].cpu;
    uint64_t report_dma = core->roles[report_role].dma;
    if (!report || report_dma == 0 || (report_dma & 0xfffu) != 0)
        return ONES_XHCI_ERR_ARGUMENT;
    xhci_zero(report, length);
    xhci_ep1_wrap_if_needed(core);
    unsigned ep1_role = xhci_role_ep1_ring(core);
    uint32_t index = dev->ep1_producer.index;
    ones_xhci_trb_t *ring =
        (ones_xhci_trb_t *)core->roles[ep1_role].cpu;
    ones_xhci_trb_t *trb = &ring[index];
    trb->parameter_lo = (uint32_t)report_dma;
    trb->parameter_hi = (uint32_t)(report_dma >> 32);
    trb->status = length;
    uint32_t control = (ONES_XHCI_TRB_TYPE_NORMAL
        << ONES_XHCI_TRB_TYPE_SHIFT) | ONES_XHCI_TRB_IOC
        | dev->ep1_producer.cycle;
    __atomic_store_n(&trb->control, control, __ATOMIC_RELEASE);
    uint64_t trb_iova = core->roles[ep1_role].dma
        + (uint64_t)index * XHCI_TRB_SIZE;
    dev->ep1_producer.index++;
    xhci_sync();
    core->mmio.write32(core->mmio.context,
        core->caps.dboff + (uint32_t)dev->ep0_slot_id * 4u, 3u);
    if (out_trb_iova)
        *out_trb_iova = trb_iova;
    return ONES_XHCI_OK;
}

int ones_xhci_copy_ep1_report(ones_xhci_controller_t *controller,
        uint8_t *out, uint16_t length)
{
    if (!controller || !out || length == 0 || length > 64u)
        return ONES_XHCI_ERR_ARGUMENT;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (!dev->ep1_ready)
        return ONES_XHCI_ERR_STATE;
    const uint8_t *report =
        core->roles[xhci_role_ep1_report(core)].cpu;
    if (!report)
        return ONES_XHCI_ERR_ARGUMENT;
    for (uint16_t i = 0; i < length; i++)
        out[i] = report[i];
    return ONES_XHCI_OK;
}

int ones_xhci_ep1_interrupt_in(ones_xhci_controller_t *controller,
        uint16_t length)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    uint64_t trb_iova = 0;
    int ret = ones_xhci_submit_interrupt_in(controller, length, &trb_iova);
    if (ret != ONES_XHCI_OK)
        return ret;
    uint64_t deadline = xhci_deadline(core->mmio.now_ns(core->mmio.context),
        core->timeout_ns);
    for (;;) {
        ones_xhci_event_t event;
        ret = ones_xhci_wait_event(controller, deadline, &event);
        if (ret == 0)
            return ONES_XHCI_ERR_TIMEOUT;
        if (ret < 0)
            return ret;
        if (event.type != ONES_XHCI_TRB_TYPE_TRANSFER_EVENT)
            continue;
        if (event.slot_id != dev->ep0_slot_id || event.endpoint_id != 3u)
            return ONES_XHCI_ERR_EVENT;
        if (event.parameter != trb_iova)
            return ONES_XHCI_ERR_EVENT;
        if (event.completion_code == 1u || event.completion_code == 13u)
            return ONES_XHCI_OK;
        if (event.completion_code == 6u)
            return ONES_XHCI_ERR_STALL;
        return ONES_XHCI_ERR_IO;
    }
}

int ones_xhci_set_ep0_max_packet(ones_xhci_controller_t *controller,
        uint16_t max_packet)
{
    if (!controller)
        return ONES_XHCI_ERR_ARGUMENT;
    if (controller->state != ONES_XHCI_STATE_RUNNING)
        return ONES_XHCI_ERR_STATE;
    ones_xhci_controller_core_t *core = &controller->core;
    ones_xhci_device_state_t *dev = xhci_active_device(core);
    if (!dev->ep0_ready)
        return ONES_XHCI_ERR_STATE;
    bool valid = false;
    if (dev->device_speed == 1)
        valid = max_packet == 8 || max_packet == 16
            || max_packet == 32 || max_packet == 64;
    else if (dev->device_speed == 2)
        valid = max_packet == 8;
    else if (dev->device_speed == 3)
        valid = max_packet == 64;
    else if (dev->device_speed == 4)
        valid = max_packet == 512;
    if (!valid)
        return ONES_XHCI_ERR_ARGUMENT;
    if (max_packet == dev->ep0_max_packet)
        return ONES_XHCI_OK;
    uint8_t *input = core->roles[ONES_XHCI_ROLE_INPUT_CONTEXT].cpu;
    if (!input)
        return ONES_XHCI_ERR_ARGUMENT;
    uint64_t input_dma = core->roles[ONES_XHCI_ROLE_INPUT_CONTEXT].dma;
    uint64_t ep0_dma = core->roles[xhci_role_ep0_ring(core)].dma;
    if ((input_dma & 0xfffu) != 0 || (ep0_dma & 0xfffu) != 0)
        return ONES_XHCI_ERR_ARGUMENT;
    xhci_zero(input, ONES_XHCI_PAGE_SIZE);
    uint32_t *ic = (uint32_t *)input;
    ic[0] = 0;
    ic[1] = 1u << 1; /* A1: EP0 Context */
    uint32_t *ep0 = &ic[16]; /* Input index 2 = DCI 1 */
    ep0[0] = 0;
    ep0[1] = ((uint32_t)max_packet << 16) | (3u << 1) | (4u << 3);
    ep0[2] = (uint32_t)(ep0_dma & ~UINT64_C(0xf)) | 1u;
    ep0[3] = (uint32_t)(ep0_dma >> 32);
    ep0[4] = 8u;
    xhci_sync();
    uint64_t trb_iova = 0;
    int ret = ones_xhci_submit_command(controller, input_dma, 0,
        (ONES_XHCI_TRB_TYPE_EVALUATE_CONTEXT << ONES_XHCI_TRB_TYPE_SHIFT)
        | ((uint32_t)dev->ep0_slot_id << 24), &trb_iova);
    if (ret != ONES_XHCI_OK)
        return ret;
    ones_xhci_event_t event;
    ret = xhci_wait_command_event(controller, trb_iova, &event);
    if (ret != ONES_XHCI_OK)
        return ret;
    if (event.slot_id != dev->ep0_slot_id)
        return ONES_XHCI_ERR_EVENT;
    dev->ep0_max_packet = max_packet;
    return ONES_XHCI_OK;
}

int ones_xhci_get_descriptor(ones_xhci_controller_t *controller,
        uint8_t descriptor_type, uint8_t descriptor_index,
        uint16_t language_id, uint16_t length)
{
    uint16_t value = ((uint16_t)descriptor_type << 8) | descriptor_index;
    return ones_xhci_control_transfer(controller, 0x80u, 6u, value,
        language_id, length);
}

int ones_xhci_set_configuration(ones_xhci_controller_t *controller,
        uint8_t configuration_value)
{
    return ones_xhci_control_transfer(controller, 0x00u, 9u,
        configuration_value, 0u, 0u);
}

int ones_xhci_set_hid_idle(ones_xhci_controller_t *controller,
        uint8_t interface_number, uint8_t duration)
{
    return ones_xhci_control_transfer(controller, 0x21u, 0x0au,
        duration, interface_number, 0u);
}

int ones_xhci_set_hid_protocol(ones_xhci_controller_t *controller,
        uint8_t interface_number, uint8_t protocol)
{
    return ones_xhci_control_transfer(controller, 0x21u, 0x0bu,
        protocol, interface_number, 0u);
}
