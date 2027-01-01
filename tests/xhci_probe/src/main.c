/*
 * ones xHCI HID probe：通过窄 device lease 让现有 drivers/usb/xhci 核心在
 * QEMU qemu-xhci + usb-kbd 上跑完整枚举和一次 boot keyboard report。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zero/abi.h>
#include <zero/experimental/capability.h>
#include <zero/experimental/capability_syscall.h>
#include <zero/experimental/clock.h>
#include <zero/experimental/clock_syscall.h>
#include <zero/experimental/construction.h>
#include <zero/experimental/construction_syscall.h>
#include <zero/experimental/device_lease.h>
#include <zero/experimental/device_lease_syscall.h>
#include <zero/experimental/endpoint.h>
#include <zero/experimental/execution_syscall.h>
#include <zero/experimental/firmware_window.h>
#include <zero/experimental/memory_object.h>
#include <zero/experimental/memory_object_syscall.h>
#include <zero/experimental/pci_window.h>
#include <zero/experimental/resource_grant.h>
#include <zero/experimental/resource_grant_syscall.h>
#include <zero/experimental/wait.h>
#include <zero/experimental/x86_64.h>
#include <zero/experimental/x86_64_syscall.h>
#include <zero/runtime.h>

#include "bundle_member.h"
#include "elf_loader.h"
#include "serial.h"
#include "boot_keyboard.h"
#include "input_event.h"
#include "hid_probe_boot.h"
#include "xhci.h"
#include <zero/experimental/construction_syscall.h>
#include <zero/experimental/endpoint_syscall.h>
#include <zero/experimental/wait_syscall.h>

#define ECAM_VA UINT64_C(0x40000000)
#define ECAM_MAP_BYTES UINT64_C(0x200000)
#define XHCI_MMIO_VA UINT64_C(0x50000000)
#define XHCI_MMIO_BYTES UINT64_C(0x4000)
#define XHCI_DMA_VA_BASE UINT64_C(0x60000000)
#define CHILD_STACK_VA UINT64_C(0x4800000)
#define CHILD_BOOT_VA UINT64_C(0x4a00000)
#define PARENT_BOOT_VA UINT64_C(0x4c00000)
#define CHILD_TEXT_VA UINT64_C(0x4d00000)
#define CONSUMER_TEXT_VA UINT64_C(0x51000000)
#define CHILD_STACK_BYTES (2 * ZERO_PAGE_SIZE)
#define XHCI_EVENT_QUEUE_DEPTH 16
#define XHCI_CLIENT_WAIT_BUDGET_NS UINT64_C(15000000000)
#define XHCI_CLIENT_PARENT_WAIT_NS UINT64_C(20000000000)
#define XHCI_EVENT_WAIT_BUDGET_NS UINT64_C(20000000000)

static long g_event_endpoint;
static uint64_t g_event_sequence;
static uint32_t g_event_dropped;

typedef struct xhci_irq_waiter {
	uint64_t lease;
	uint64_t sequence;
} xhci_irq_waiter_t;

static xhci_irq_waiter_t g_irq_waiter;

static int wait_lease_irq(void *context, uint64_t deadline_ns,
		uint64_t *out_sequence) {
	xhci_irq_waiter_t *waiter = context;
	zero_experimental_device_lease_irq_event_t event;
	__builtin_memset(&event, 0, sizeof(event));
	int64_t ret = zero_experimental_device_lease_wait_irq(waiter->lease,
		waiter->sequence, deadline_ns, 0, &event);
	if (ret != 0)
		return (int)ret;
	if (event.size != sizeof(event)
			|| event.epoch != ZERO_EXPERIMENTAL_DEVICE_LEASE_ABI_EPOCH
			|| event.reserved != 0)
		return -1;
	waiter->sequence = event.sequence;
	if (out_sequence)
		*out_sequence = event.sequence;
	return 0;
}

static ones_serial_t g_log;
static long g_com1_grant = -1;

static void com1_put(char byte) {
	if (g_com1_grant < 0)
		return;
	for (uint64_t spin = 0; spin < 1000000u; spin++) {
		int64_t lsr = zero_experimental_x86_64_pio_read(
			(uint64_t)g_com1_grant, 5, 1);
		if (lsr < 0 || (lsr & 0x20))
			break;
	}
	(void)zero_experimental_x86_64_pio_write((uint64_t)g_com1_grant,
		0, 1, (uint8_t)byte);
}

static void com1_write(const char *bytes, unsigned length) {
	for (unsigned i = 0; i < length; i++) {
		if (bytes[i] == '\n')
			com1_put('\r');
		com1_put(bytes[i]);
	}
}

static __attribute__((unused)) long open_com1(long pio_space) {
	zero_experimental_resource_grant_create_request_t request = {
		.size = sizeof(request),
		.epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
		.kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO,
		.base = 0x3f8u,
		.length = 8,
		.rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_PIO_RIGHT_MASK,
	};
	long grant = zero_experimental_resource_grant_create(
		(uint64_t)pio_space, &request);
	if (grant < 0)
		return -1;
	/* 真机 COM1 在 kernel terminal seize 前未初始化；按 115200 8N1 配置。 */
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 1, 1, 0x00);
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 3, 1, 0x80);
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 0, 1, 0x01);
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 1, 1, 0x00);
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 3, 1, 0x03);
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 2, 1, 0xc7);
	(void)zero_experimental_x86_64_pio_write((uint64_t)grant, 4, 1, 0x0b);
	return grant;
}

static void log_write(const char *bytes, unsigned length) {
	ones_serial_write(&g_log, bytes, length);
	com1_write(bytes, length);
}

static void log_dec(uint64_t value) {
	char digits[20];
	unsigned count = 0;
	do {
		digits[count++] = (char)('0' + (value % 10u));
		value /= 10u;
	} while (value);
	while (count)
		log_write(&digits[--count], 1);
}

static __attribute__((unused)) void log_sdec(int64_t value) {
	if (value < 0) {
		log_write("-", 1);
		log_dec((uint64_t)(-(value + 1)) + 1u);
	} else {
		log_dec((uint64_t)value);
	}
}

static void log_hex(uint64_t value, unsigned digits) {
	static const char table[] = "0123456789abcdef";
	if (digits > 16)
		digits = 16;
	for (unsigned shift = digits * 4; shift; shift -= 4)
		log_write(&table[(value >> (shift - 4)) & 0xfu], 1);
}

static const uint16_t g_role_directions[ONES_XHCI_CORE_ROLE_COUNT] = {
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_FROM_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_BIDIRECTIONAL,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_BIDIRECTIONAL,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_FROM_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_BIDIRECTIONAL,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_TO_DEVICE,
	ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_FROM_DEVICE,
};

static __attribute__((noreturn)) void fail(uint64_t code) {
	const char prefix[] = "xhci-hid: fail ";
	log_write(prefix, sizeof(prefix) - 1u);
	log_dec(code);
	log_write("\n", 1);
	process_exit(code);
	__builtin_trap();
}

static void log_text(const char *text) {
	uint64_t length = 0;
	while (text && text[length]) length++;
	if (length) log_write(text, length);
}

typedef struct hid_event_message {
	zero_experimental_endpoint_send_descriptor_t descriptor;
	ones_input_event_t event;
} hid_event_message_t;

static void send_input_event(const ones_input_event_t *event) {
	hid_event_message_t message;
	__builtin_memset(&message, 0, sizeof(message));
	message.descriptor.size = sizeof(message);
	message.descriptor.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH;
	message.descriptor.inline_offset =
		(uint32_t)__builtin_offsetof(hid_event_message_t, event);
	message.descriptor.inline_length = sizeof(ones_input_event_t);
	message.event = *event;
	message.event.sequence = g_event_sequence;
	message.event.dropped = g_event_dropped;
	if (zero_experimental_endpoint_send((uint64_t)g_event_endpoint,
			&message.descriptor) != 0) {
		g_event_dropped++;
		fail(146);
	}
	g_event_sequence++;
}

static void send_hid_event(const ones_hid_key_event_t *event) {
	ones_input_event_t wire;
	__builtin_memset(&wire, 0, sizeof(wire));
	wire.kind = ONES_INPUT_EVENT_KIND_KEY;
	wire.code = event->usage;
	wire.flags = event->pressed ? ONES_INPUT_EVENT_PRESSED : 0;
	send_input_event(&wire);
}

static long create_client_process(uint64_t quota_domain, uint64_t *out_identity) {
	uint64_t rights =
		ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_CREATE_THREAD
		| ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_MAP_MEMORY
		| ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSTALL_CAPABILITY
		| ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_INSPECT
		| ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_BIND_LIFETIME
		| ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_WAIT
		| ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_RIGHT_TERMINATE
		| CAP_RIGHT_CLOSE;
	zero_experimental_construction_process_create_descriptor_t create = {
		.size = sizeof(create),
		.version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
		.quota_domain = quota_domain,
		.rights = rights,
		.abi_identity = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_IDENTITY_ZERO_NATIVE,
	};
	long process = zero_experimental_construction_process_create(&create);
	if (process < 0)
		fail(147);
	zero_experimental_construction_process_inspect_descriptor_t inspect = {
		.size = sizeof(inspect),
		.version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
	};
	if (zero_experimental_construction_process_inspect(process, &inspect)
			|| inspect.state != ZERO_EXPERIMENTAL_CONSTRUCTION_PROCESS_STATE_INERT
			|| inspect.process_identity == 0)
		fail(147);
	if (out_identity)
		*out_identity = inspect.process_identity;
	return process;
}

static void launch_client(long client, const ones_bundle_member_t *member,
		const void *boot, uint64_t boot_size) {
	if (!member || member->size == 0 || !boot
			|| boot_size == 0 || boot_size > ZERO_PAGE_SIZE)
		fail(148);
	uint64_t entry = 0;
	if (elf_load((uint64_t)client, member->bytes, member->size, &entry) != 0)
		fail(148);
	long stack = zero_memory_create(CHILD_STACK_BYTES,
		CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0);
	if (stack < 0
			|| zero_experimental_construction_memory_map_into_process(
				stack, client, CHILD_STACK_VA,
				MEMORY_PROT_READ | MEMORY_PROT_WRITE))
		fail(149);
	long boot_memory = zero_memory_create(ZERO_PAGE_SIZE,
		CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0);
	if (boot_memory < 0
			|| zero_memory_map(boot_memory, PARENT_BOOT_VA,
				MEMORY_PROT_READ | MEMORY_PROT_WRITE))
		fail(149);
	__builtin_memcpy((void *)(uintptr_t)PARENT_BOOT_VA, boot, boot_size);
	if (zero_experimental_construction_memory_map_into_process(boot_memory,
			client, CHILD_BOOT_VA, MEMORY_PROT_READ)
			|| zero_memory_unmap(boot_memory))
		fail(149);
	zero_experimental_construction_thread_create_request_t request = {
		.size = sizeof(request),
		.version = ZERO_EXPERIMENTAL_CONSTRUCTION_ABI_EPOCH,
		.process = (uint64_t)client,
		.instruction_pointer = entry,
		.stack_pointer = CHILD_STACK_VA + CHILD_STACK_BYTES - 16,
		.stack_base = CHILD_STACK_VA,
		.stack_size = CHILD_STACK_BYTES,
		.rights = ZERO_EXPERIMENTAL_CONSTRUCTION_THREAD_RIGHT_START
			| CAP_RIGHT_CLOSE,
		.initial_argument0 = CHILD_BOOT_VA,
		.initial_argument1 = 0,
	};
	long thread = zero_experimental_construction_thread_create(&request);
	if (thread < 0
			|| zero_experimental_construction_thread_start(thread) != 0)
		fail(149);
}

static uint64_t wait_client_exit(long client, uint64_t identity) {
	long now = zero_clock_monotonic();
	if (now < 0)
		fail(150);
	zero_experimental_wait_process_wait_descriptor_t wait = {
		.size = sizeof(wait),
		.version = ZERO_EXPERIMENTAL_WAIT_ABI_EPOCH,
		.deadline_ns = (uint64_t)now + XHCI_CLIENT_PARENT_WAIT_NS,
	};
	if (zero_experimental_wait_process_wait(client, &wait)
			|| wait.exit_record.record_size != sizeof(wait.exit_record)
			|| wait.exit_record.record_version
				!= ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_RECORD_VERSION
			|| wait.exit_record.reason
				!= ZERO_EXPERIMENTAL_WAIT_PROCESS_EXIT_REASON_NORMAL
			|| wait.exit_record.process_identity != identity)
		fail(151);
	return (uint64_t)wait.exit_record.status;
}

static long create_event_endpoint(uint64_t quota_domain) {
	zero_experimental_endpoint_create_descriptor_t endpoint_create = {
		.size = sizeof(endpoint_create),
		.version = ZERO_EXPERIMENTAL_ENDPOINT_ABI_EPOCH,
		.queue_depth = XHCI_EVENT_QUEUE_DEPTH,
		.maximum_inline_bytes = sizeof(ones_input_event_t),
		.maximum_queued_inline_bytes =
			XHCI_EVENT_QUEUE_DEPTH * sizeof(ones_input_event_t),
		.rights = ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND
			| ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE
			| ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SHUTDOWN
			| CAP_RIGHT_DUPLICATE | CAP_RIGHT_CLOSE,
		.capability_flags = CAP_ENTRY_DELEGATABLE,
		.quota_domain = quota_domain,
		.lifetime_owner_process = 0,
	};
	long endpoint = zero_experimental_endpoint_create(&endpoint_create);
	if (endpoint < 0)
		fail(146);
	return endpoint;
}

static uint32_t mmio_read32(void *context, uint32_t offset) {
	volatile uint8_t *base = context;
	return *(const volatile uint32_t *)(base + offset);
}

static uint64_t mmio_read64(void *context, uint32_t offset) {
	volatile uint8_t *base = context;
	return *(const volatile uint64_t *)(base + offset);
}

static void mmio_write32(void *context, uint32_t offset, uint32_t value) {
	volatile uint8_t *base = context;
	*(volatile uint32_t *)(base + offset) = value;
}

static void mmio_write64(void *context, uint32_t offset, uint64_t value) {
	volatile uint8_t *base = context;
	*(volatile uint64_t *)(base + offset) = value;
}

static uint64_t mmio_now_ns(void *context) {
	(void)context;
	int64_t now = zero_clock_monotonic();
	return now < 0 ? 0 : (uint64_t)now;
}

static void mmio_relax(void *context) {
	(void)context;
	asm volatile("pause" ::: "memory");
}

static long mmio_grant_create(long space, uint64_t base, uint64_t length) {
	zero_experimental_resource_grant_create_request_t request = {
		.size = sizeof(request),
		.epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
		.kind = ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO,
		.base = base,
		.length = length,
		.rights = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_RIGHT_MASK,
	};
	return zero_experimental_resource_grant_create((uint64_t)space, &request);
}

static int mmio_grant_map(long grant, uint64_t offset, uint64_t length,
		uint64_t target) {
	zero_experimental_resource_grant_mmio_map_request_t request = {
		.size = sizeof(request),
		.epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
		.flags = ZERO_EXPERIMENTAL_RESOURCE_GRANT_MMIO_MAP_FIXED_NOREPLACE,
		.offset = offset,
		.length = length,
		.target_virtual_address = target,
		.protections = ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_READ
			| ZERO_EXPERIMENTAL_RESOURCE_GRANT_PROT_WRITE,
	};
	return (int)zero_experimental_resource_grant_mmio_map((uint64_t)grant,
		&request);
}

static int mmio_grant_unmap(long grant, uint64_t target, uint64_t length) {
	zero_experimental_resource_grant_mmio_unmap_request_t request = {
		.size = sizeof(request),
		.epoch = ZERO_EXPERIMENTAL_RESOURCE_GRANT_ABI_EPOCH,
		.target_virtual_address = target,
		.length = length,
	};
	return (int)zero_experimental_resource_grant_mmio_unmap((uint64_t)grant,
		&request);
}

static uint32_t ecam_cfg_read(volatile uint32_t *ecam, uint64_t base,
		uint16_t offset, unsigned width) {
	uint32_t word = ecam[base + (offset >> 2)];
	uint32_t shift = (uint32_t)(offset & 3u) * 8u;
	if (width == 1u)
		return (word >> shift) & 0xffu;
	if (width == 2u)
		return (word >> shift) & 0xffffu;
	return word;
}

static void find_xhci(const void *bootstrap, uint16_t *segment, uint8_t *bus,
		uint8_t *device, uint8_t *function, uint64_t *bar0) {
	const zero_experimental_construction_bootstrap_firmware_window_payload_t *fw =
		zero_experimental_construction_bootstrap_find(bootstrap,
			ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_ATTACHMENT_FWMW,
			NULL);
	if (!fw || (fw->flags & ZERO_EXPERIMENTAL_CONSTRUCTION_BOOTSTRAP_FLAG_ABSENT)
			|| !fw->handle)
		fail(102);
	uint64_t window = 0;
	if (zero_experimental_pci_window_open(fw->handle, 0, &window) != 0
			|| !window)
		fail(103);
	zero_experimental_pci_window_descriptor_t descriptor;
	if (zero_experimental_pci_window_describe(window, &descriptor)
			!= (int64_t)sizeof(descriptor)
			|| descriptor.size != sizeof(descriptor)
			|| descriptor.length < ECAM_MAP_BYTES)
		fail(104);
	if (zero_experimental_pci_window_map(window, 0, ECAM_MAP_BYTES, ECAM_VA)
			!= 0)
		fail(105);
	volatile uint32_t *ecam = (volatile uint32_t *)(uintptr_t)ECAM_VA;
	uint64_t found_offset = 0;
	int found = -1;
	uint32_t found_id = 0;
	for (uint32_t dev = 0; dev < 32 && found < 0; dev++) {
		for (uint32_t fn = 0; fn < 8; fn++) {
			uint64_t base = (uint64_t)dev * 0x8000u / 4u
				+ (uint64_t)fn * 0x1000u / 4u;
			uint32_t id = ecam[base];
			if (id == 0xffffffffu || (id & 0xffffu) == 0xffffu)
				continue;
			uint32_t class_rev = ecam[base + 2];
			if ((class_rev >> 24) != 0x0cu
					|| ((class_rev >> 16) & 0xffu) != 0x03u
					|| ((class_rev >> 8) & 0xffu) != 0x30u)
				continue;
			found = (int)((dev << 3) | fn);
			found_offset = base;
			found_id = id;
			break;
		}
	}
	if (found < 0) fail(106);
	{
		uint64_t cap_base = found_offset;
		uint32_t status = ecam_cfg_read(ecam, cap_base, 0x06u, 2);
		uint32_t cap_ptr = ecam_cfg_read(ecam, cap_base, 0x34u, 1) & 0xffu;
		log_text("xhci-hid: pci status=");
		log_hex(status, 4);
		log_text(" cap_ptr=");
		log_hex(cap_ptr, 2);
		log_text("\n");
		for (unsigned step = 0; step < 48 && cap_ptr >= 0x40u
				&& cap_ptr < 0xf4u; step++) {
			uint32_t hdr = ecam_cfg_read(ecam, cap_base,
				(uint16_t)cap_ptr, 2);
			uint32_t id = hdr & 0xffu;
			uint32_t next = (hdr >> 8) & 0xffu;
			log_text("xhci-hid: cap off=");
			log_hex(cap_ptr, 2);
			log_text(" id=");
			log_hex(id, 2);
			if (id == 0x11u) {
				uint32_t ctl = ecam_cfg_read(ecam, cap_base,
					(uint16_t)(cap_ptr + 2u), 2);
				uint32_t table = ecam_cfg_read(ecam, cap_base,
					(uint16_t)(cap_ptr + 4u), 4);
				uint32_t pba = ecam_cfg_read(ecam, cap_base,
					(uint16_t)(cap_ptr + 8u), 4);
				log_text(" msix_ctl=");
				log_hex(ctl, 4);
				log_text(" table=");
				log_hex(table, 8);
				log_text(" pba=");
				log_hex(pba, 8);
			}
			log_text("\n");
			if (id == 0x11u || next == 0)
				break;
			cap_ptr = next;
		}
	}
	log_text("xhci-hid: pci location=");
	log_dec((uint64_t)(found >> 3));
	log_text(".");
	log_dec((uint64_t)(found & 7));
	log_text(" id=");
	log_hex(found_id, 8);
	log_text("\n");
	uint64_t base = found_offset;
	uint32_t bar_lo = ecam[base + 4];
	uint32_t bar_hi = ecam[base + 5];
	if (bar_lo == 0xffffffffu || bar_hi == 0xffffffffu
			|| (bar_lo & 1u) != 0 || (bar_lo & 0x6u) != 0x4u)
		fail(107);
	uint64_t value = (uint64_t)(bar_lo & ~0x0fu)
		| ((uint64_t)bar_hi << 32);
	if (value == 0 || (value & (ZERO_PAGE_SIZE - 1u)) != 0)
		fail(107);
	*segment = 0;
	*bus = 0;
	*device = (uint8_t)(found >> 3);
	*function = (uint8_t)(found & 7);
	*bar0 = value;
	if (zero_experimental_pci_window_unmap(window, ECAM_VA, ECAM_MAP_BYTES) != 0)
		fail(108);
	if (zero_cap_close(window) != 0) fail(108);
}


#ifdef ONES_XHCI_MONITOR
/* 真机诊断模式：扫描所有 root port，配置最多两个 HID 设备并持续输出状态变化。 */
typedef struct xhci_monitor_device {
	uint8_t slot;
	uint8_t proto;
	uint16_t report_len;
	uint64_t trb_iova;
	bool pending;
	uint8_t last_buttons;
	ones_hid_boot_keyboard_t keyboard;
} xhci_monitor_device_t;


static void monitor_log_kbdstate(const ones_usb_boot_keyboard_t *report) {
	log_text("xhci-hid: kbdstate mod=");
	log_hex(report->modifiers, 2);
	log_text(" keys=");
	for (unsigned k = 0; k < 6; k++) {
		if (k) log_text(",");
		log_hex(report->keys[k], 2);
	}
	log_text("\n");
}

static void monitor_poll(ones_xhci_controller_t *controller,
		uint16_t max_ports) {
	xhci_monitor_device_t devices[ONES_XHCI_MAX_DEVICES];
	__builtin_memset(devices, 0, sizeof(devices));
	unsigned found = 0;
	log_text("xhci-hid: monitor scan ports=");
	log_dec(max_ports);
	log_text("\n");
	uint32_t op = controller->core.caps.caplength;
	log_text("xhci-hid: usbcmd=");
	log_hex(controller->core.mmio.read32(controller->core.mmio.context, op + 0x00u), 8);
	log_text(" usbsts=");
	log_hex(controller->core.mmio.read32(controller->core.mmio.context, op + 0x04u), 8);
	log_text(" config=");
	log_hex(controller->core.mmio.read32(controller->core.mmio.context, op + 0x38u), 8);
	log_text("\n");
	for (uint8_t p = 1; p <= max_ports; p++) {
		uint32_t sc = controller->core.mmio.read32(controller->core.mmio.context,
			op + 0x400u + (uint32_t)(p - 1u) * 0x10u);
		if ((sc & 0xfffu) != 0u) {
			log_text("xhci-hid: raw port=");
			log_dec(p);
			log_text(" sc=");
			log_hex(sc, 8);
			log_text("\n");
		}
	}
	uint64_t scan_start = mmio_now_ns(NULL);
	for (uint8_t port = 1; port <= max_ports && found < ONES_XHCI_MAX_DEVICES;
			port++) {
		bool connected = false;
		if (ones_xhci_port_connected(controller, port, &connected)
				!= ONES_XHCI_OK || !connected)
			continue;
		log_text("xhci-hid: port ");
		log_dec(port);
		log_text(" connected\n");
		if (ones_xhci_select_device(controller, (uint8_t)found)
				!= ONES_XHCI_OK) {
			log_text("xhci-hid: monitor select failed\n");
			continue;
		}
		uint8_t speed = 0;
		if (ones_xhci_port_reset(controller, port, &speed)
				!= ONES_XHCI_OK) {
			log_text("xhci-hid: port reset failed\n");
			continue;
		}
		uint8_t slot = 0;
		if (ones_xhci_enable_slot(controller, &slot) != ONES_XHCI_OK) {
			log_text("xhci-hid: enable slot failed\n");
			continue;
		}
		if (ones_xhci_address_device(controller, slot, port, speed)
				!= ONES_XHCI_OK) {
			log_text("xhci-hid: address failed slot=");
			log_dec(slot);
			log_text("\n");
			(void)ones_xhci_disable_slot(controller, slot);
			continue;
		}
		ones_usb_device_desc_t desc;
		ones_usb_hid_info_t hid;
		int rc = ones_xhci_enumerate_hid(controller, &desc, &hid);
		if (rc != ONES_XHCI_OK
				|| (hid.interface_protocol != 1u
					&& hid.interface_protocol != 2u)) {
			log_text("xhci-hid: skip port=");
			log_dec(port);
			log_text(" rc=");
			log_dec((uint64_t)(int64_t)rc);
			log_text("\n");
			(void)ones_xhci_disable_slot(controller, slot);
			continue;
		}
		xhci_monitor_device_t *device = &devices[found];
		device->slot = slot;
		device->proto = hid.interface_protocol;
		device->report_len = hid.max_packet != 0u ? hid.max_packet
			: (hid.interface_protocol == 1u ? 8u : 3u);
		device->pending = false;
		device->last_buttons = 0;
		ones_hid_boot_keyboard_reset(&device->keyboard);
		log_text("xhci-hid: enumerated slot=");
		log_dec(slot);
		log_text(" proto=");
		log_dec(hid.interface_protocol);
		log_text(" port=");
		log_dec(port);
		log_text(" vendor=");
		log_hex(desc.idVendor, 4);
		log_text(" product=");
		log_hex(desc.idProduct, 4);
		log_text("\n");
		found++;
	}
	(void)scan_start;
	if (found == 0)
		fail(160);
	/* 为每个设备提交一个 interrupt IN，之后按 event slot/TRB 分发。 */
	for (unsigned i = 0; i < found; i++) {
		if (ones_xhci_select_device(controller, (uint8_t)i) != ONES_XHCI_OK)
			fail(161);
		if (ones_xhci_submit_interrupt_in(controller,
				devices[i].report_len, &devices[i].trb_iova)
				!= ONES_XHCI_OK)
			fail(162);
		devices[i].pending = true;
	}
	log_text("xhci-hid: monitor ready\n");
	for (;;) {
		ones_xhci_event_t event;
		uint64_t deadline = mmio_now_ns(NULL) + XHCI_EVENT_WAIT_BUDGET_NS;
		int rc = ones_xhci_wait_event(controller, deadline, &event);
		if (rc == 0)
			continue;
		if (rc < 0)
			fail(163);
		if (event.type != ONES_XHCI_TRB_TYPE_TRANSFER_EVENT
				|| event.endpoint_id != 3u)
			continue;
		for (unsigned i = 0; i < found; i++) {
			xhci_monitor_device_t *device = &devices[i];
			if (!device->pending || event.slot_id != device->slot
					|| event.parameter != device->trb_iova)
				continue;
			device->pending = false;
			if (ones_xhci_select_device(controller, (uint8_t)i)
					!= ONES_XHCI_OK)
				fail(164);
			if (event.completion_code == 1u
					|| event.completion_code == 13u) {
				uint8_t report[64];
				__builtin_memset(report, 0, sizeof(report));
				if (ones_xhci_copy_ep1_report(controller, report,
						device->report_len) != ONES_XHCI_OK)
					fail(165);
				unsigned actual_len = device->report_len;
				if (event.residual < actual_len)
					actual_len -= event.residual;
				else
					actual_len = 0;
				if (device->proto == 1u) {
					ones_usb_boot_keyboard_t keyboard;
					if (ones_usb_parse_boot_keyboard(report,
							actual_len, &keyboard)
							== ONES_USB_OK) {
						ones_hid_key_event_t events[24];
						int count = ones_hid_boot_keyboard_update(
							&device->keyboard, keyboard.keys,
							keyboard.modifiers, events, 24);
						if (count > 0) {
							monitor_log_kbdstate(&keyboard);
							for (int j = 0; j < count; j++)
								log_text(events[j].pressed
									? "xhci-hid: press\n"
									: "xhci-hid: release\n");
						}
					}
				} else {
					ones_usb_boot_mouse_t mouse;
					if (ones_usb_parse_boot_mouse(report,
							actual_len, &mouse)
							== ONES_USB_OK) {
						if (mouse.x != 0 || mouse.y != 0
								|| mouse.wheel != 0
								|| mouse.buttons
								!= device->last_buttons) {
							log_text("xhci-hid: mousestate dx=");
							log_sdec(mouse.x);
							log_text(" dy=");
							log_sdec(mouse.y);
							log_text(" buttons=");
							log_hex(
								mouse.buttons, 2);
							log_text(" wheel=");
							log_sdec(mouse.wheel);
							log_text("\n");
						}
						device->last_buttons = mouse.buttons;
					}
				}
			} else {
				log_text("xhci-hid: transfer cc=");
				log_dec(event.completion_code);
				log_text("\n");
			}
			if (ones_xhci_submit_interrupt_in(controller,
					device->report_len, &device->trb_iova)
					!= ONES_XHCI_OK)
				fail(166);
			device->pending = true;
			break;
		}
	}
}
#endif

__attribute__((noreturn)) void ones_init(uint64_t bootstrap, uint64_t bytes) {
	zero_experimental_construction_bootstrap_facts_t facts;
	if (!bootstrap
			|| zero_experimental_construction_bootstrap_open(
				(const void *)bootstrap, (size_t)bytes, &facts) != 0
			|| !facts.root_quota_domain || facts.page_size != ZERO_PAGE_SIZE)
		fail(101);
	ones_bundle_member_t client_member, broker_member;
#ifndef ONES_XHCI_MONITOR
	if (ones_bundle_find(facts.bundle_address, facts.bundle_bytes, "client",
			&client_member)
			|| ones_bundle_find(facts.bundle_address, facts.bundle_bytes,
				"broker", &broker_member))
		fail(145);
#endif

	long pio_space = zero_experimental_resource_grant_root_open(
		ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_PIO);
	if (pio_space < 0) fail(110);
	if (ones_serial_open(&g_log, pio_space, 0x2f8u) < 0) fail(110);
#ifdef ONES_XHCI_MONITOR
	g_com1_grant = open_com1(pio_space);
#endif
	log_text("xhci-hid: start\n");

	uint16_t segment = 0;
	uint8_t bus = 0;
	uint8_t device = 0;
	uint8_t function = 0;
	uint64_t bar0 = 0;
	find_xhci((const void *)bootstrap, &segment, &bus, &device, &function,
		&bar0);
	log_text("xhci-hid: pci bar0=");
	log_hex(bar0, 12);
	log_text("\n");

	uint64_t bdf = ZERO_EXPERIMENTAL_DEVICE_LEASE_BDF(segment, bus, device,
		function);
	int64_t lease = zero_experimental_device_lease_open(bdf);
	if (lease < 0) {
		log_text("xhci-hid: lease open rc=");
		log_dec((uint64_t)(int64_t)lease);
		log_text(" bdf=");
		log_hex(bdf, 16);
		log_text("\n");
		fail(120);
	}
	g_irq_waiter.lease = (uint64_t)lease;
	g_irq_waiter.sequence = 0;

	const unsigned all_role_count = ONES_XHCI_MAX_ROLES;
	uint64_t memory_handles[ONES_XHCI_MAX_ROLES] = {0};
	uint64_t dma_iovas[ONES_XHCI_MAX_ROLES] = {0};
	for (uint16_t role = 0; role < all_role_count; role++) {
		zero_experimental_device_lease_dma_role_result_t result = {0};
		uint16_t direction = role < ONES_XHCI_CORE_ROLE_COUNT
			? g_role_directions[role]
			: ZERO_EXPERIMENTAL_DEVICE_LEASE_DIR_BIDIRECTIONAL;
		int64_t dma_rc = zero_experimental_device_lease_dma_role(
			(uint64_t)lease, role, direction,
			ZERO_EXPERIMENTAL_DEVICE_LEASE_ROLE_BYTES, &result);
		if (dma_rc != 0 || result.size != sizeof(result)
				|| result.epoch != ZERO_EXPERIMENTAL_DEVICE_LEASE_ABI_EPOCH) {
			log_text("xhci-hid: dma_role rc=");
			log_dec((uint64_t)(int64_t)dma_rc);
			log_text(" role=");
			log_dec(role);
			log_text(" size=");
			log_dec(result.size);
			log_text(" epoch=");
			log_dec(result.epoch);
			log_text("\n");
			fail(121);
		}
		uint64_t va = XHCI_DMA_VA_BASE + (uint64_t)role * ZERO_PAGE_SIZE;
		if (zero_memory_map(result.memory_handle, (uintptr_t)va,
				MEMORY_PROT_READ | MEMORY_PROT_WRITE) != 0)
			fail(122);
		memory_handles[role] = result.memory_handle;
		dma_iovas[role] = result.iova;
	}
	int64_t allow_rc = zero_experimental_device_lease_allow(
		(uint64_t)lease);
	if (allow_rc != 0) {
		log_text("xhci-hid: allow rc=");
		log_dec((uint64_t)(int64_t)allow_rc);
		log_text("\n");
		fail(123);
	}
	int64_t route_rc = zero_experimental_device_lease_msix_route(
		(uint64_t)lease);
	if (route_rc != 0) {
		log_text("xhci-hid: msix route rc=");
		log_dec((uint64_t)(int64_t)route_rc);
		log_text("\n");
		fail(124);
	}

	long mmio_space = zero_experimental_resource_grant_root_open(
		ZERO_EXPERIMENTAL_RESOURCE_GRANT_KIND_MMIO);
	if (mmio_space < 0) fail(125);
	long mmio_grant = mmio_grant_create(mmio_space, bar0, XHCI_MMIO_BYTES);
	if (mmio_grant < 0) fail(126);
	if (mmio_grant_map(mmio_grant, 0, XHCI_MMIO_BYTES, XHCI_MMIO_VA) != 0)
		fail(127);
	int64_t arm_rc = zero_experimental_device_lease_arm((uint64_t)lease);
	if (arm_rc != 0) {
		log_text("xhci-hid: arm rc=");
		log_dec((uint64_t)(int64_t)arm_rc);
		log_text("\n");
		fail(128);
	}

	ones_xhci_mmio_ops_t ops = {
		.read32 = mmio_read32,
		.read64 = mmio_read64,
		.write32 = mmio_write32,
		.write64 = mmio_write64,
		.now_ns = mmio_now_ns,
		.relax = mmio_relax,
		.context = (void *)(uintptr_t)XHCI_MMIO_VA,
	};
	ones_xhci_caps_t caps;
	int caps_rc = ones_xhci_read_caps(&ops, XHCI_MMIO_BYTES, &caps);
	log_text("xhci-hid: caps rc=");
	log_dec((uint64_t)(int64_t)caps_rc);
	log_text(" hccparams1=");
	log_hex(ops.read32(ops.context, 0x10u), 8);
	log_text(" hcsparams2=");
	log_hex(ops.read32(ops.context, 0x08u), 8);
	log_text(" caplength=");
	log_hex(ops.read32(ops.context, 0x00u) & 0xffu, 2);
	log_text(" dboff=");
	log_hex(ops.read32(ops.context, 0x14u), 8);
	log_text(" rtsoff=");
	log_hex(ops.read32(ops.context, 0x18u), 8);
	log_text(" scratchpad=");
	log_dec((uint64_t)caps.scratchpad_count);
	log_text("\n");
	if (caps_rc != ONES_XHCI_OK
			|| caps.scratchpad_count > ONES_XHCI_MAX_SCRATCHPAD)
		fail(129);
	ones_xhci_config_t config = {0};
	config.mmio = &ops;
	config.bar0_length = XHCI_MMIO_BYTES;
	config.iova_limit = UINT64_C(0x100000000);
	config.timeout_ns = UINT64_C(20000000000);
	config.wait_irq = wait_lease_irq;
	config.wait_irq_context = &g_irq_waiter;
	config.scratchpad_count = caps.scratchpad_count;
	config.role_count = ONES_XHCI_CORE_ROLE_COUNT
		+ (caps.scratchpad_count ? 1u + caps.scratchpad_count : 0u);
	for (unsigned i = 0; i < config.role_count; i++) {
		config.roles[i].cpu = (uint8_t *)(uintptr_t)(XHCI_DMA_VA_BASE
			+ (uint64_t)i * ZERO_PAGE_SIZE);
		config.roles[i].dma = dma_iovas[i];
	}
	ones_xhci_controller_t controller;
	if (ones_xhci_prepare(&controller, &config) != ONES_XHCI_OK) fail(130);
	if (ones_xhci_reset(&controller) != ONES_XHCI_OK) fail(131);
	if (ones_xhci_program(&controller) != ONES_XHCI_OK) fail(132);
	if (ones_xhci_start(&controller) != ONES_XHCI_OK) fail(133);
#ifdef ONES_XHCI_MONITOR
	monitor_poll(&controller, caps.max_ports);
#endif

	uint8_t port = 0;
	uint64_t started = mmio_now_ns(NULL);
	for (;;) {
		for (uint8_t candidate = 1; candidate <= caps.max_ports; candidate++) {
			bool connected = false;
			if (ones_xhci_port_connected(&controller, candidate, &connected)
					== ONES_XHCI_OK && connected) {
				port = candidate;
				break;
			}
		}
		if (port != 0) break;
		if (mmio_now_ns(NULL) - started > UINT64_C(3000000000))
			fail(134);
		mmio_relax(NULL);
	}
	uint8_t speed = 0;
	if (ones_xhci_port_reset(&controller, port, &speed) != ONES_XHCI_OK)
		fail(135);
	uint8_t slot = 0;
	if (ones_xhci_enable_slot(&controller, &slot) != ONES_XHCI_OK)
		fail(136);
	if (ones_xhci_address_device(&controller, slot, port, speed)
			!= ONES_XHCI_OK)
		fail(137);
	ones_usb_device_desc_t device_desc;
	ones_usb_hid_info_t hid;
	if (ones_xhci_enumerate_hid(&controller, &device_desc, &hid)
			!= ONES_XHCI_OK)
		fail(138);
	log_text("xhci-hid: enumerated slot=");
	log_dec(slot);
	log_text(" proto=");
	log_dec(hid.interface_protocol);
	log_text("\n");

	/* 事件出口：driver -> broker -> 两个独立 client（fanout + 状态）。 */
	g_event_endpoint = create_event_endpoint(facts.root_quota_domain);
	long out_first_endpoint = create_event_endpoint(facts.root_quota_domain);
	long out_second_endpoint = create_event_endpoint(facts.root_quota_domain);

	uint64_t broker_identity = 0;
	long broker = create_client_process(facts.root_quota_domain,
		&broker_identity);
	long broker_source = zero_cap_derive((uint64_t)g_event_endpoint, broker,
		ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE | CAP_RIGHT_CLOSE, 0, 0);
	long broker_out_first = zero_cap_derive((uint64_t)out_first_endpoint,
		broker, ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND | CAP_RIGHT_CLOSE,
		0, 0);
	long broker_out_second = zero_cap_derive((uint64_t)out_second_endpoint,
		broker, ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_SEND | CAP_RIGHT_CLOSE,
		0, 0);
	if (broker_source < 0 || broker_out_first < 0 || broker_out_second < 0)
		fail(146);
	xhci_probe_broker_boot_t broker_boot = {
		.magic = XHCI_PROBE_BROKER_BOOT_MAGIC,
		.source_handle = (uint64_t)broker_source,
		.out_first_handle = (uint64_t)broker_out_first,
		.out_second_handle = (uint64_t)broker_out_second,
		.wait_budget_ns = XHCI_CLIENT_WAIT_BUDGET_NS,
	};
	launch_client(broker, &broker_member, &broker_boot, sizeof(broker_boot));

	uint16_t expected_kind = hid.interface_protocol == 2
		? ONES_INPUT_EVENT_KIND_POINTER : ONES_INPUT_EVENT_KIND_KEY;
	long text_memory = zero_memory_create(ZERO_PAGE_SIZE,
		CAP_RIGHT_MEMORY_MAP | CAP_RIGHT_CLOSE, 0);
	if (text_memory < 0
			|| zero_memory_map(text_memory, CONSUMER_TEXT_VA,
				MEMORY_PROT_READ | MEMORY_PROT_WRITE) != 0)
		fail(149);
	__builtin_memset((void *)(uintptr_t)CONSUMER_TEXT_VA, 0, ZERO_PAGE_SIZE);
	long client[2] = {0, 0};
	uint64_t client_identity[2] = {0, 0};
	xhci_probe_client_boot_t client_boot[2];
	for (unsigned i = 0; i < 2; i++) {
		client[i] = create_client_process(facts.root_quota_domain,
			&client_identity[i]);
		uint64_t text_va = 0;
		if (i == 0) {
			if (zero_experimental_construction_memory_map_into_process(
					text_memory, client[i], CHILD_TEXT_VA,
					MEMORY_PROT_READ | MEMORY_PROT_WRITE) != 0)
				fail(149);
			text_va = CHILD_TEXT_VA;
		}
		long client_event = zero_cap_derive(
			(uint64_t)(i == 0 ? out_first_endpoint : out_second_endpoint),
			client[i],
			ZERO_EXPERIMENTAL_ENDPOINT_RIGHT_RECEIVE | CAP_RIGHT_CLOSE,
			0, 0);
		if (client_event < 0)
			fail(146);
		client_boot[i] = (xhci_probe_client_boot_t) {
			.magic = XHCI_PROBE_CLIENT_BOOT_MAGIC,
			.event_handle = (uint64_t)client_event,
			.expected_usage = 0x04,
			.wait_budget_ns = XHCI_CLIENT_WAIT_BUDGET_NS,
			.expected_kind = expected_kind,
			.expected_dx = 8,
			.text_va = text_va,
		};
		launch_client(client[i], &client_member, &client_boot[i],
			sizeof(client_boot[i]));
	}

	ones_hid_boot_keyboard_t keyboard_state;
	ones_hid_boot_keyboard_reset(&keyboard_state);
	bool saw_press = false;
	bool saw_release = false;
	bool saw_pointer = false;
	uint8_t pressed_usage = 0;
	if (expected_kind == ONES_INPUT_EVENT_KIND_POINTER) {
		for (;;) {
			ones_usb_boot_mouse_t report;
			if (ones_xhci_read_boot_mouse(&controller, &report)
					!= ONES_XHCI_OK)
				fail(139);
			log_text("xhci-hid: mousestate dx=");
			log_dec((uint64_t)(int64_t)report.x);
			log_text(" dy=");
			log_dec((uint64_t)(int64_t)report.y);
			log_text(" buttons=");
			log_hex(report.buttons, 2);
			log_text("\n");
			if (report.x != 0 || report.y != 0 || report.buttons != 0) {
				ones_input_event_t wire;
				__builtin_memset(&wire, 0, sizeof(wire));
				wire.kind = ONES_INPUT_EVENT_KIND_POINTER;
				wire.code = report.buttons;
				wire.dx = report.x;
				wire.dy = report.y;
				wire.buttons = report.buttons;
				send_input_event(&wire);
			}
			if (report.x == 8) {
				saw_pointer = true;
				break;
			}
		}
		log_text("xhci-hid: PASS pointer dx=8\n");
	} else {
		for (;;) {
			ones_usb_boot_keyboard_t report;
			if (ones_xhci_read_boot_keyboard(&controller, &report)
					!= ONES_XHCI_OK)
				fail(139);
			ones_hid_key_event_t events[24];
			int event_count = ones_hid_boot_keyboard_update(&keyboard_state,
				report.keys, report.modifiers, events, 24);
			if (event_count < 0) fail(144);
			if (event_count > 0) {
				log_text("xhci-hid: kbdstate mod=");
				log_hex(report.modifiers, 2);
				log_text(" keys=");
				for (unsigned k = 0; k < 6; k++) {
					if (k) log_text(",");
					log_hex(report.keys[k], 2);
				}
				log_text("\n");
			}
			for (int i = 0; i < event_count; i++) {
				char ascii = 0;
				bool shift = (report.modifiers & 0x22u) != 0;
				int mapped = ones_hid_keymap_ascii(events[i].usage, shift,
					&ascii);
				log_text(events[i].pressed ? "xhci-hid: press usage="
					: "xhci-hid: release usage=");
				log_hex(events[i].usage, 2);
				if (mapped && ascii >= 0x20 && ascii < 0x7f) {
					log_text(" char='");
					log_write(&ascii, 1);
					log_text("'");
				}
				log_text("\n");
				send_hid_event(&events[i]);
				if (events[i].pressed && mapped) {
					saw_press = true;
					pressed_usage = events[i].usage;
				} else if (!events[i].pressed && saw_press
						&& events[i].usage == pressed_usage) {
					saw_release = true;
				}
			}
			if (saw_press && saw_release) break;
		}
		log_text("xhci-hid: PASS usage=");
		log_hex(pressed_usage, 2);
		log_text("\n");
	}
	if (expected_kind == ONES_INPUT_EVENT_KIND_POINTER && !saw_pointer)
		fail(139);
	(void)saw_pointer;
	if (zero_experimental_endpoint_shutdown((uint64_t)g_event_endpoint,
			ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND) != 0)
		fail(147);
	uint64_t broker_status = wait_client_exit(broker, broker_identity);
	if (broker_status != 0)
		fail(148 + broker_status);
	if (zero_experimental_endpoint_shutdown((uint64_t)out_first_endpoint,
			ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND) != 0
			|| zero_experimental_endpoint_shutdown(
				(uint64_t)out_second_endpoint,
				ZERO_EXPERIMENTAL_ENDPOINT_SHUTDOWN_SEND) != 0)
		fail(147);
	for (unsigned i = 0; i < 2; i++) {
		uint64_t client_status = wait_client_exit(client[i],
			client_identity[i]);
		if (client_status != 0)
			fail(148 + client_status);
	}
	if (zero_cap_close((uint64_t)g_event_endpoint) != 0
			|| zero_cap_close((uint64_t)out_first_endpoint) != 0
			|| zero_cap_close((uint64_t)out_second_endpoint) != 0)
		fail(147);
	if (expected_kind == ONES_INPUT_EVENT_KIND_KEY) {
		const volatile xhci_probe_consumer_text_t *consumer_text =
			(const volatile xhci_probe_consumer_text_t *)(uintptr_t)CONSUMER_TEXT_VA;
		uint32_t length = __atomic_load_n(&consumer_text->length,
			__ATOMIC_ACQUIRE);
		if (length >= sizeof(consumer_text->text))
			fail(152);
		log_text("xhci-hid: consumer text='");
		for (uint32_t i = 0; i < length; i++)
			log_write((const char *)&consumer_text->text[i], 1);
		log_text("'\n");
	}
	if (zero_memory_unmap(text_memory) != 0
			|| zero_cap_close(text_memory) != 0)
		fail(147);
	log_text("xhci-hid: broker+2 clients PASS\n");

	if (ones_xhci_stop(&controller) != ONES_XHCI_OK) fail(140);
	for (unsigned i = 0; i < all_role_count; i++) {
		if (!memory_handles[i]) continue;
		if (zero_memory_unmap(memory_handles[i]) != 0) fail(141);
		if (zero_cap_close(memory_handles[i]) != 0) fail(141);
	}
	if (mmio_grant_unmap(mmio_grant, XHCI_MMIO_VA, XHCI_MMIO_BYTES) != 0)
		fail(142);
	if (zero_cap_close(mmio_grant) != 0) fail(142);
	if (zero_cap_close(mmio_space) != 0) fail(142);
	if (zero_experimental_device_lease_revoke((uint64_t)lease) != 0)
		fail(143);
	log_text("xhci-hid: done\n");
	zero_thread_exit();
}
