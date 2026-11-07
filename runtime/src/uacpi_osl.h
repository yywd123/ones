#pragma once

#include <stdint.h>

/* ones root 的 firmware window / uACPI OSL 配置入口。 */
int ones_firmware_window_configure(uint64_t window_handle,
        uint32_t region_count, uint64_t rsdp_physical);
int ones_uacpi_heap_init(void);
uint32_t ones_uacpi_denied_reason(void);
