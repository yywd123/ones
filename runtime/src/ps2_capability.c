#include "ps2_capability.h"

#include <zero/experimental/device.h>
#include <zero/runtime.h>
#include <zero/experimental/execution.h>

static uint64_t handle_for(const ones_ps2_capability_io_t *context,
        uint16_t port)
{
    if (port == context->data_port)
        return context->data_handle;
    if (port == context->status_port)
        return context->status_handle;
    return 0;
}

static int capability_read(uint16_t port, uint8_t *out, void *opaque)
{
    ones_ps2_capability_io_t *context = opaque;
    uint64_t handle = handle_for(context, port);
    if (!out || !handle)
        return -1;
    long ret = zero_syscall6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_READ,
        handle, 0, 1, 0, 0, 0);
    if (ret < 0)
        return (int)ret;
    *out = (uint8_t)ret;
    return 0;
}

static int capability_write(uint16_t port, uint8_t value, void *opaque)
{
    ones_ps2_capability_io_t *context = opaque;
    uint64_t handle = handle_for(context, port);
    if (!handle)
        return -1;
    long ret = zero_syscall6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE,
        handle, 0, 1, value, 0, 0);
    return ret < 0 ? (int)ret : 0;
}

void ones_ps2_capability_ops(ones_ps2_capability_io_t *context,
        ones_ps2_io_ops_t *ops)
{
    if (!context || !ops)
        return;
    *ops = (ones_ps2_io_ops_t) {
        .read = capability_read,
        .write = capability_write,
        .context = context,
    };
}
