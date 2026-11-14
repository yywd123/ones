/* host 设备发现原型：只读 namespace/_CRS，不产生硬件 effect。 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>

extern uacpi_status ones_host_initialize(void);

typedef struct com2_resources {
	uint64_t io_base;
	uint64_t io_length;
	uint64_t irq;
	uint8_t irq_trigger;
	uint8_t irq_polarity;
	bool has_io;
	bool has_irq;
} com2_resources_t;

static uacpi_iteration_decision collect_resource(void *user,
		uacpi_resource *resource) {
	com2_resources_t *out = user;
	/* 类型化数据在 resource->io/irq 等 union 成员里；不能把 resource 强转子类型。 */
	switch(resource->type) {
	case UACPI_RESOURCE_TYPE_IO:
		out->io_base = resource->io.minimum;
		out->io_length = resource->io.length;
		out->has_io = true;
		break;
	case UACPI_RESOURCE_TYPE_FIXED_IO:
		out->io_base = resource->fixed_io.address;
		out->io_length = resource->fixed_io.length;
		out->has_io = true;
		break;
	case UACPI_RESOURCE_TYPE_IRQ:
		if(resource->irq.num_irqs) {
			out->irq = resource->irq.irqs[0];
			out->irq_trigger = resource->irq.triggering;
			out->irq_polarity = resource->irq.polarity;
			out->has_irq = true;
		}
		break;
	case UACPI_RESOURCE_TYPE_EXTENDED_IRQ:
		if(resource->extended_irq.num_irqs) {
			out->irq = resource->extended_irq.irqs[0];
			out->irq_trigger = resource->extended_irq.triggering;
			out->irq_polarity = resource->extended_irq.polarity;
			out->has_irq = true;
		}
		break;
	default:
		break;
	}
	return UACPI_ITERATION_DECISION_CONTINUE;
}

typedef struct find_context {
	uacpi_namespace_node *device;
} find_context_t;

static uacpi_iteration_decision find_pnp0501(void *user,
		uacpi_namespace_node *node, uacpi_u32 depth) {
	(void)depth;
	find_context_t *ctx = user;
	uacpi_object_type type = UACPI_OBJECT_UNINITIALIZED;
	if(uacpi_namespace_node_type(node, &type) != UACPI_STATUS_OK
			|| type != UACPI_OBJECT_DEVICE)
		return UACPI_ITERATION_DECISION_CONTINUE;
	uacpi_object *hid = NULL;
	uacpi_status hid_status = uacpi_eval_simple_string(node, "_HID", &hid);
	if(hid_status != UACPI_STATUS_OK || !hid)
		return UACPI_ITERATION_DECISION_CONTINUE;
	uacpi_data_view view = {0};
	bool match = false;
	if(uacpi_object_get_string(hid, &view) == UACPI_STATUS_OK)
		match = view.length >= 7
			&& memcmp(view.const_text, "PNP0501", 7) == 0;
	uacpi_object_unref(hid);
	if(!match)
		return UACPI_ITERATION_DECISION_CONTINUE;
	ctx->device = node;
	return UACPI_ITERATION_DECISION_BREAK;
}

int ones_produce_com2(char *out, size_t capacity) {
	if(!out || capacity == 0)
		return -1;
	uacpi_status status = ones_host_initialize();
	if(status != UACPI_STATUS_OK)
		return -10 - (int)status;
	status = uacpi_namespace_load();
	if(status != UACPI_STATUS_OK)
		return -20 - (int)status;
	find_context_t ctx = {0};
	status = uacpi_namespace_for_each_child_simple(uacpi_namespace_root(),
		find_pnp0501, &ctx);
	if(status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
		return -30 - (int)status;
	if(!ctx.device)
		return -2;
	uint64_t uid = 0;
	if(uacpi_eval_simple_integer(ctx.device, "_UID", &uid) != UACPI_STATUS_OK)
		return -3;
	if(uid != 2)
		return -4;
	uacpi_resources *resources = NULL;
	if(uacpi_get_current_resources(ctx.device, &resources) != UACPI_STATUS_OK
			|| !resources)
		return -5;
	com2_resources_t found = {0};
	status = uacpi_for_each_resource(resources, collect_resource, &found);
	uacpi_free_resources(resources);
	if(status != UACPI_STATUS_OK)
		return -6;
	if(!found.has_io || !found.has_irq)
		return -7;
	if(found.io_base != 0x2f8 || found.io_length != 8 || found.irq != 3)
		return -8;
	int written = snprintf(out, capacity,
		"{\"locator\":{\"kind\":\"FIRMWARE_DEVICE\",\"hid\":\"PNP0501\","
		"\"uid\":%u,\"uid_declared\":%u},"
		"\"class\":\"16550\",\"instance\":\"COM2\","
		"\"pio\":{\"base\":%llu,\"length\":%llu},"
		"\"irq\":{\"line\":%llu,\"trigger\":%u,\"polarity\":%u}}\n",
		(unsigned)uid,
		1u, /* QEMU DSDT 为 COM2 显式声明 _UID */
		(unsigned long long)found.io_base,
		(unsigned long long)found.io_length,
		(unsigned long long)found.irq,
		(unsigned)found.irq_trigger, (unsigned)found.irq_polarity);
	if(written < 0 || (size_t)written >= capacity)
		return -9;
	return 0;
}
