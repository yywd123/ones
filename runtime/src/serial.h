/* 用户态日志的出口：一段自己拿到的 PIO 授权，往串口 THR 直接写字节。
 *
 * 内核只保留 emergency_serial，没有给用户态"打日志"的接口；想把日志打出来，
 * 就按普通 PIO 资源去申请一段 COM 端口，自己写。这样日志的多寡、格式和时机
 * 都是调用方的策略，不需要内核配合。
 */
#ifndef ONES_RUNTIME_SERIAL_H
#define ONES_RUNTIME_SERIAL_H

#include <stdint.h>

typedef struct {
    long grant;   /* 覆盖 THR 的 PIO 授权（至少 1 字节宽） */
} ones_serial_t;

void ones_serial_bind(ones_serial_t *serial, long grant);
void ones_serial_write(ones_serial_t *serial, const char *bytes, uint64_t length);
void ones_serial_write_dec(ones_serial_t *serial, uint64_t value);
void ones_serial_write_hex(ones_serial_t *serial, uint64_t value, unsigned digits);

#endif
