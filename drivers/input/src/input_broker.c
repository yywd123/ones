#include "input_broker.h"

#include <stddef.h>

void ones_input_broker_reset(ones_input_broker_t *broker) {
	if (!broker) return;
	for (unsigned i = 0; i < sizeof(broker->keys); i++)
		broker->keys[i] = 0;
}

static int key_was_pressed(const ones_input_broker_t *broker, uint16_t code) {
	return (broker->keys[code >> 3] >> (code & 7u)) & 1u;
}

static void key_set(ones_input_broker_t *broker, uint16_t code, int down) {
	uint8_t bit = (uint8_t)(1u << (code & 7u));
	if (down)
		broker->keys[code >> 3] |= bit;
	else
		broker->keys[code >> 3] &= (uint8_t)~bit;
}

int ones_input_broker_apply(ones_input_broker_t *broker,
		const ones_input_event_t *event) {
	if (!broker || !event) return -1;
	if (event->reserved != 0
			|| (event->flags & ~(ONES_INPUT_EVENT_PRESSED
				| ONES_INPUT_EVENT_SYNTHESIZED)) != 0)
		return -1;
	if (event->kind == ONES_INPUT_EVENT_KIND_KEY) {
		if (event->code >= 256) return -1;
		key_set(broker, event->code,
			(event->flags & ONES_INPUT_EVENT_PRESSED) != 0);
		return 0;
	}
	/* 指针状态/位移分发留待完整 broker；当前切片只接受归一化键盘事件。 */
	return event->kind == ONES_INPUT_EVENT_KIND_POINTER ? 0 : -1;
}

int ones_input_broker_release_all(ones_input_broker_t *broker,
		ones_input_event_t *events, unsigned capacity) {
	if (!broker || (!events && capacity)) return -1;
	unsigned count = 0;
	for (unsigned code = 0; code < 256; code++) {
		if (!key_was_pressed(broker, (uint16_t)code))
			continue;
		if (count >= capacity) return -2;
		ones_input_event_t event;
		__builtin_memset(&event, 0, sizeof(event));
		event.kind = ONES_INPUT_EVENT_KIND_KEY;
		event.code = (uint16_t)code;
		event.flags = ONES_INPUT_EVENT_SYNTHESIZED;
		events[count++] = event;
	}
	ones_input_broker_reset(broker);
	return (int)count;
}
