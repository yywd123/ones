/*
 * xHCI HID 事件 client：只持有 endpoint receive cap，不接触 controller/lease。
 * 它按 HID usage 验证同一键的 press/release；驱动侧是否真的产出事件，以它
 * 的退出状态为准。
 */
#include <stdint.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>
#include <zero/runtime.h>
#include <zero/experimental/endpoint_syscall.h>

#include "input_event.h"
#include "hid_probe_boot.h"
#include "boot_keyboard.h"

typedef struct client_receive {
	zero_experimental_endpoint_receive_descriptor_t descriptor;
	ones_input_event_t event;
} client_receive_t;

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused) {
	(void)unused;
	const volatile xhci_probe_client_boot_t *boot =
		(const volatile xhci_probe_client_boot_t *)boot_va;
	uint64_t status = 40;
	if (!boot || boot->magic != XHCI_PROBE_CLIENT_BOOT_MAGIC
			|| boot->event_handle == 0 || boot->wait_budget_ns == 0)
		goto finish;
	long now = zero_clock_monotonic();
	if (now < 0) {
		status = 41;
		goto finish;
	}
	uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;
	uint16_t expected_kind = boot->expected_kind
		? (uint16_t)boot->expected_kind : ONES_INPUT_EVENT_KIND_KEY;
	int saw_press = 0, saw_release = 0, saw_other = 0, saw_pointer = 0;
	uint8_t shift = 0;
	volatile xhci_probe_consumer_text_t *consumer_text =
		(volatile xhci_probe_consumer_text_t *)(uintptr_t)boot->text_va;
	for (;;) {
		client_receive_t receive;
		__builtin_memset(&receive, 0, sizeof(receive));
		receive.descriptor.size = sizeof(receive);
		receive.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
		receive.descriptor.flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT;
		receive.descriptor.deadline_ns = deadline;
		receive.descriptor.inline_offset =
			(uint32_t)__builtin_offsetof(client_receive_t, event);
		receive.descriptor.inline_capacity = sizeof(ones_input_event_t);
		long received = zero_experimental_endpoint_receive(
			boot->event_handle, &receive.descriptor);
		if (received == -SYSCALL_EOBJCLOSED) {
			if (expected_kind == ONES_INPUT_EVENT_KIND_POINTER)
				status = saw_pointer ? 0 : (saw_other ? 73 : 70);
			else if (!(saw_press && saw_release))
				status = saw_press ? 72 : (saw_other ? 73 : 70);
			else
				status = 0;
			goto finish;
		}
		if (received == -SYSCALL_ETIMEDOUT || received == -SYSCALL_EAGAIN) {
			if (expected_kind == ONES_INPUT_EVENT_KIND_POINTER)
				status = saw_pointer ? 75 : (saw_other ? 73 : 70);
			else
				status = saw_press && saw_release ? 75
					: (saw_press ? 72 : (saw_other ? 73 : 70));
			goto finish;
		}
		if (received != 0) {
			status = 42;
			goto finish;
		}
		if (receive.descriptor.inline_length != sizeof(ones_input_event_t)) {
			status = 43;
			goto finish;
		}
		if (receive.event.kind != expected_kind
				|| receive.event.reserved != 0) {
			if (receive.event.kind != expected_kind) {
				saw_other = 1;
				continue;
			}
			status = 44;
			goto finish;
		}
		if (expected_kind == ONES_INPUT_EVENT_KIND_POINTER) {
			if (receive.event.flags != 0) {
				status = 44;
				goto finish;
			}
			if (receive.event.dx == boot->expected_dx)
				saw_pointer = 1;
			continue;
		}
		if ((receive.event.flags
				& ~(ONES_INPUT_EVENT_PRESSED
					| ONES_INPUT_EVENT_SYNTHESIZED)) != 0) {
			status = 44;
			goto finish;
		}
		if (receive.event.code == 0xe1 || receive.event.code == 0xe5) {
			shift = (receive.event.flags & ONES_INPUT_EVENT_PRESSED) != 0;
			continue;
		}
		if (receive.event.code != boot->expected_usage) {
			saw_other = 1;
			continue;
		}
		if (receive.event.flags & ONES_INPUT_EVENT_PRESSED) {
			if (consumer_text) {
				char ascii = 0;
				if (ones_hid_keymap_ascii((uint8_t)receive.event.code,
						shift != 0, &ascii)) {
					uint32_t length = consumer_text->length;
					if (length < sizeof(consumer_text->text) - 1) {
						consumer_text->text[length] = ascii;
						consumer_text->text[length + 1] = 0;
						__atomic_store_n(&consumer_text->length,
							length + 1, __ATOMIC_RELEASE);
					}
				}
			}
			saw_press = 1;
			continue;
		}
		if (saw_press)
			saw_release = 1;
	}
finish:
	process_exit(status);
	__builtin_trap();
}
