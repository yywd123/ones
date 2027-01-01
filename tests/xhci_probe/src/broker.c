/*
 * xHCI HID input broker（最小切片）：从 driver 收归一化 HID usage 事件，
 * 维护 pressed 状态，并 fanout 到两个独立客户端 endpoint。源关闭时给仍按下
 * 的键补发 synthesized release，再关闭两个下游发送侧。
 */
#include <stdint.h>

#include <zero/experimental/clock.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution.h>
#include <zero/runtime.h>
#include <zero/experimental/endpoint_syscall.h>

#include "input_event.h"
#include "input_broker.h"
#include "hid_probe_boot.h"

typedef struct broker_receive {
	zero_experimental_endpoint_receive_descriptor_t descriptor;
	ones_input_event_t event;
} broker_receive_t;

typedef struct broker_send {
	zero_experimental_endpoint_send_descriptor_t descriptor;
	ones_input_event_t event;
} broker_send_t;

static int forward_event(uint64_t handle, const ones_input_event_t *event) {
	broker_send_t message;
	__builtin_memset(&message, 0, sizeof(message));
	message.descriptor.size = sizeof(message);
	message.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
	message.descriptor.inline_offset =
		(uint32_t)__builtin_offsetof(broker_send_t, event);
	message.descriptor.inline_length = sizeof(ones_input_event_t);
	message.event = *event;
	return zero_experimental_endpoint_send(handle, &message.descriptor) == 0
		? 0 : -1;
}

__attribute__((noreturn)) void child_entry(uint64_t boot_va, uint64_t unused) {
	(void)unused;
	const volatile xhci_probe_broker_boot_t *boot =
		(const volatile xhci_probe_broker_boot_t *)boot_va;
	uint64_t status = 50;
	if (!boot || boot->magic != XHCI_PROBE_BROKER_BOOT_MAGIC
			|| !boot->source_handle || !boot->out_first_handle
			|| !boot->out_second_handle || !boot->wait_budget_ns)
		goto finish;
	long now = zero_clock_monotonic();
	if (now < 0) {
		status = 51;
		goto finish;
	}
	uint64_t deadline = (uint64_t)now + boot->wait_budget_ns;
	ones_input_broker_t broker_state;
	ones_input_broker_reset(&broker_state);
	for (;;) {
		broker_receive_t receive;
		__builtin_memset(&receive, 0, sizeof(receive));
		receive.descriptor.size = sizeof(receive);
		receive.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
		receive.descriptor.flags = ZERO_EXPERIMENTAL_ENDPOINT_OP_WAIT;
		receive.descriptor.deadline_ns = deadline;
		receive.descriptor.inline_offset =
			(uint32_t)__builtin_offsetof(broker_receive_t, event);
		receive.descriptor.inline_capacity = sizeof(ones_input_event_t);
		long received = zero_experimental_endpoint_receive(
			boot->source_handle, &receive.descriptor);
		if (received == -SYSCALL_EOBJCLOSED)
			break;
		if (received == -SYSCALL_ETIMEDOUT || received == -SYSCALL_EAGAIN) {
			status = 70;
			goto finish;
		}
		if (received != 0) {
			status = 52;
			goto finish;
		}
		if (receive.descriptor.inline_length != sizeof(ones_input_event_t)) {
			status = 53;
			goto finish;
		}
		if (ones_input_broker_apply(&broker_state, &receive.event) != 0) {
			status = 54;
			goto finish;
		}
		if (forward_event(boot->out_first_handle, &receive.event)
				|| forward_event(boot->out_second_handle,
					&receive.event)) {
			status = 55;
			goto finish;
		}
	}
	/* 源关闭：给仍按下的键补发 release，保证客户端不会永久卡键。 */
	ones_input_event_t releases[32];
	int release_count = ones_input_broker_release_all(&broker_state,
		releases, 32);
	if (release_count < 0) {
		status = 56;
		goto finish;
	}
	for (int i = 0; i < release_count; i++) {
		if (forward_event(boot->out_first_handle, &releases[i])
				|| forward_event(boot->out_second_handle, &releases[i])) {
			status = 56;
			goto finish;
		}
	}
	status = 0;
finish:
	process_exit(status);
	__builtin_trap();
}
