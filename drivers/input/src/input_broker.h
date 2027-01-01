#pragma once

#include <stdint.h>

#include "input_event.h"

/* 最小设备无关 broker 核心：按下状态 + 源关闭时的 synthesized release。 */
typedef struct ones_input_broker {
	uint8_t keys[32];
} ones_input_broker_t;

void ones_input_broker_reset(ones_input_broker_t *broker);

/* 校验并应用一条归一化事件；返回值 0 成功，负值表示事件非法。 */
int ones_input_broker_apply(ones_input_broker_t *broker,
		const ones_input_event_t *event);

/*
 * 把仍按下的键转成 synthesized release 事件并清空状态。
 * events 容量不足或参数错误返回负值；返回写入的事件条数。
 */
int ones_input_broker_release_all(ones_input_broker_t *broker,
		ones_input_event_t *events, unsigned capacity);
