#include "serial.h"

#include <zero/experimental/device.h>
#include <zero/runtime.h>

void ones_serial_bind(ones_serial_t *serial, long grant)
{
    if (serial)
        serial->grant = grant;
}

static void put_byte(const ones_serial_t *serial, char byte)
{
    /* 端口偏移 0 = THR，宽度 1：每字节一次 PIO_WRITE，日志量小，不折腾批量。 */
    (void)zero_syscall6(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PIO_WRITE,
        (uint64_t)serial->grant, 0, 1, (uint64_t)(uint8_t)byte, 0, 0);
}

void ones_serial_write(ones_serial_t *serial, const char *bytes, uint64_t length)
{
    if (!serial || serial->grant < 0 || !bytes)
        return;
    for (uint64_t index = 0; index < length; index++)
        put_byte(serial, bytes[index]);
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
