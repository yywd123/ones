#pragma once

#include <stdint.h>

#define XHCI_PROBE_CLIENT_BOOT_MAGIC UINT64_C(0x4f4e455358484353) /* "ONESXHCS" */

typedef struct xhci_probe_client_boot {
	uint64_t magic;
	uint64_t event_handle;
	uint64_t expected_usage;
	uint64_t wait_budget_ns;
	uint64_t expected_kind; /* 0 视为 KEY，兼容旧构造 */
	int64_t expected_dx;
	uint64_t text_va; /* 可选：消费者把输入映射后的文本写回共享页 */
} xhci_probe_client_boot_t;

typedef struct xhci_probe_consumer_text {
	volatile uint32_t length;
	char text[64];
} xhci_probe_consumer_text_t;

#define XHCI_PROBE_BROKER_BOOT_MAGIC UINT64_C(0x4f4e455358484342) /* "ONESXHCB" */

typedef struct xhci_probe_broker_boot {
	uint64_t magic;
	uint64_t source_handle;
	uint64_t out_first_handle;
	uint64_t out_second_handle;
	uint64_t wait_budget_ns;
} xhci_probe_broker_boot_t;
