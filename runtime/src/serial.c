#include "serial.h"

#include <zero/experimental/x86_64.h>
#include <zero/experimental/x86_64_syscall.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/resource_grant_syscall.h>
#include <zero/runtime.h>

void ones_serial_bind(ones_serial_t *serial, long grant)
{
    if (serial)
        serial->grant = grant;
}

long ones_serial_open(ones_serial_t *serial, long pio_space, uint16_t port)
{
    if (!serial || pio_space < 0)
        return -1;
    zero_experimental_resource_grant_create_request_t request = {
        .size = sizeof(request),
        .epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
        .kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
        .base = port,
        .length = 1,
        .rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK,
    };
    long grant = zero_experimental_resource_grant_create(
        (uint64_t)pio_space, &request);
    if (grant >= 0) {
        serial->grant = grant;
        serial->space = pio_space;
    }
    return grant;
}

int ones_serial_reacquire(ones_serial_t *serial)
{
    long space = zero_experimental_resource_grant_root_open(
        ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO);
    if (space < 0)
        return -1;
    if (ones_serial_open(serial, space, 0x2f8u) < 0) {
        (void)zero_cap_close((uint64_t)space);
        return -1;
    }
    serial->space = space;
    return 0;
}

static void put_byte(const ones_serial_t *serial, char byte)
{
    /* 端口偏移 0 = THR，宽度 1：每字节一次 PIO_WRITE，日志量小，不折腾批量。 */
    (void)zero_experimental_x86_64_pio_write(
        (uint64_t)serial->grant, 0, 1, (uint32_t)(uint8_t)byte);
}

void ones_serial_write(ones_serial_t *serial, const char *bytes, uint64_t length)
{
    if (!serial || serial->grant < 0 || !bytes)
        return;
    for (uint64_t index = 0; index < length; index++) {
        if (bytes[index] == '\n')
            put_byte(serial, '\r');
        put_byte(serial, bytes[index]);
    }
}

void ones_serial_write_dec(ones_serial_t *serial, uint64_t value)
{
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value);
    while (count)
        put_byte(serial, digits[--count]);
}

void ones_serial_write_hex(ones_serial_t *serial, uint64_t value, unsigned digits)
{
    static const char table[] = "0123456789abcdef";
    if (digits > 16)
        digits = 16;
    for (unsigned shift = digits * 4; shift; shift -= 4)
        put_byte(serial, table[(value >> (shift - 4)) & 0xfu]);
}
