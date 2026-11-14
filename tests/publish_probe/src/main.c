/*
 * ones publish probe：用公开 PUBLISH ABI 发布一个不在 Kernel 静态 profile
 * 中的固件身份 locator，并验证重复发布得到 -EEXIST。
 * 不 claim、不触碰硬件；COM1 locator 仅作为 catalog 测试键。
 */
#include <stdint.h>

#include <zero/experimental/capability.h>
#include <zero/experimental/device.h>
#include <zero/experimental/execution.h>

static long invoke(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                   uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t fourth asm("r10") = d;
    register uint64_t fifth asm("r8") = e;
    register uint64_t sixth asm("r9") = f;
    asm volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                 "r"(fourth), "r"(fifth), "r"(sixth) : "rcx", "r11", "memory");
    return (long)number;
}

static __attribute__((noreturn)) void finish(uint64_t status) {
    invoke(SYSCALL_PROCESS_EXIT, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

void ones_init(void) {
    long catalog = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_CATALOG_OPEN,
        0, 0, 0, 0, 0, 0);
    if (catalog < 0) finish(2);

    zero_experimental_device_publish_request_t request;
    __builtin_memset(&request, 0, sizeof(request));
    request.size = sizeof(request);
    request.epoch = ZERO_EXPERIMENTAL_DEVICE_ABI_EPOCH;
    request.class_identity.low
        = ZERO_EXPERIMENTAL_DEVICE_CLASS_LEGACY_UART_16550_LOW;
    request.class_identity.high
        = ZERO_EXPERIMENTAL_DEVICE_CLASS_LEGACY_UART_16550_HIGH;
    request.locator.kind
        = ZERO_EXPERIMENTAL_DEVICE_LOCATOR_KIND_FIRMWARE_DEVICE;
    request.locator.firmware_hid = ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_HID(
        'P', 'N', 'P', '0', '5', '0', '1', 0);
    request.locator.firmware_uid = 0;
    request.locator.firmware_flags
        = ZERO_EXPERIMENTAL_DEVICE_FIRMWARE_FLAG_UID_DECLARED;
    request.property_count = 1;
    request.properties[0].namespace_id
        = ZERO_EXPERIMENTAL_DEVICE_PROPERTY_NAMESPACE_PLATFORM;
    request.properties[0].key
        = ZERO_EXPERIMENTAL_DEVICE_PROPERTY_PLATFORM_INSTANCE;
    request.properties[0].value = 1;
    request.resource_count = 1;
    request.resources[0].key = 1;
    request.resources[0].length = 8;
    request.resources[0].operation_rights
        = ZERO_EXPERIMENTAL_DEVICE_PIO_RIGHT_MASK;
    request.resources[0].minimum_granularity = 1;
    request.resources[0].policy0 = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_MASK;
    request.resources[0].type = ZERO_EXPERIMENTAL_DEVICE_RESOURCE_PIO;
    request.resources[0].detail0 = 0x3f8;
    request.resources[0].detail1 = 8;
    request.resources[0].detail2 = ZERO_EXPERIMENTAL_DEVICE_PIO_WIDTH_MASK;

    long first = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
        (uint64_t)catalog, (uint64_t)&request, 0, 0, 0, 0);
    if (first != 0) finish(3);
    long duplicate = invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
        (uint64_t)catalog, (uint64_t)&request, 0, 0, 0, 0);
    if (duplicate != -17) finish(4);

    request.expected_generation = 1;
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
            (uint64_t)catalog, (uint64_t)&request, 0, 0, 0, 0) != 0)
        finish(6);
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
            (uint64_t)catalog, (uint64_t)&request, 0, 0, 0, 0)
            != -SYSCALL_ESTALE)
        finish(7);
    request.expected_generation = 2;
    if (invoke(ZERO_EXPERIMENTAL_DEVICE_SYSCALL_PUBLISH,
            (uint64_t)catalog, (uint64_t)&request, 0, 0, 0, 0) != 0)
        finish(8);

    if (invoke(SYSCALL_CAP_CLOSE, (uint64_t)catalog, 0, 0, 0, 0, 0) != 0)
        finish(5);
    invoke(SYSCALL_THREAD_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}
