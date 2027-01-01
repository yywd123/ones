#include "boot_keyboard.h"

static int contains(const uint8_t keys[6], uint8_t usage) {
	for (unsigned i = 0; i < 6; i++)
		if (keys[i] == usage) return 1;
	return 0;
}

void ones_hid_boot_keyboard_reset(ones_hid_boot_keyboard_t *keyboard) {
	if (!keyboard) return;
	keyboard->keys[0] = keyboard->keys[1] = keyboard->keys[2] = 0;
	keyboard->keys[3] = keyboard->keys[4] = keyboard->keys[5] = 0;
	keyboard->modifiers = 0;
}

int ones_hid_boot_keyboard_update(ones_hid_boot_keyboard_t *keyboard,
		const uint8_t keys[6], uint8_t modifiers,
		ones_hid_key_event_t *events, unsigned capacity) {
	if (!keyboard || !keys || (!events && capacity)) return -1;
	ones_hid_key_event_t pending[24];
	unsigned count = 0;

	for (unsigned bit = 0; bit < 8; bit++) {
		uint8_t mask = (uint8_t)(1u << bit);
		int was = (keyboard->modifiers & mask) != 0;
		int now = (modifiers & mask) != 0;
		if (was == now) continue;
		pending[count].usage = (uint8_t)(0xe0u + bit);
		pending[count].pressed = (uint8_t)(now ? 1 : 0);
		count++;
	}
	for (unsigned i = 0; i < 6; i++) {
		uint8_t usage = keys[i];
		if (usage == 0 || contains(keyboard->keys, usage)) continue;
		int duplicate = 0;
		for (unsigned j = 0; j < count; j++)
			if (pending[j].usage == usage && pending[j].pressed) duplicate = 1;
		if (duplicate) continue;
		pending[count].usage = usage;
		pending[count].pressed = 1;
		count++;
	}
	for (unsigned i = 0; i < 6; i++) {
		uint8_t usage = keyboard->keys[i];
		if (usage == 0 || contains(keys, usage)) continue;
		int duplicate = 0;
		for (unsigned j = 0; j < count; j++)
			if (pending[j].usage == usage && !pending[j].pressed) duplicate = 1;
		if (duplicate) continue;
		pending[count].usage = usage;
		pending[count].pressed = 0;
		count++;
	}
	if (count > capacity) return -28;
	for (unsigned i = 0; i < count; i++) events[i] = pending[i];
	for (unsigned i = 0; i < 6; i++) keyboard->keys[i] = keys[i];
	keyboard->modifiers = modifiers;
	return (int)count;
}

typedef struct {
	uint8_t usage;
	char base;
	char shifted;
} hid_key_entry_t;

static const hid_key_entry_t hid_keymap[] = {
	{0x04, 'a', 'A'}, {0x05, 'b', 'B'}, {0x06, 'c', 'C'}, {0x07, 'd', 'D'},
	{0x08, 'e', 'E'}, {0x09, 'f', 'F'}, {0x0a, 'g', 'G'}, {0x0b, 'h', 'H'},
	{0x0c, 'i', 'I'}, {0x0d, 'j', 'J'}, {0x0e, 'k', 'K'}, {0x0f, 'l', 'L'},
	{0x10, 'm', 'M'}, {0x11, 'n', 'N'}, {0x12, 'o', 'O'}, {0x13, 'p', 'P'},
	{0x14, 'q', 'Q'}, {0x15, 'r', 'R'}, {0x16, 's', 'S'}, {0x17, 't', 'T'},
	{0x18, 'u', 'U'}, {0x19, 'v', 'V'}, {0x1a, 'w', 'W'}, {0x1b, 'x', 'X'},
	{0x1c, 'y', 'Y'}, {0x1d, 'z', 'Z'},
	{0x1e, '1', '!'}, {0x1f, '2', '@'}, {0x20, '3', '#'}, {0x21, '4', '$'},
	{0x22, '5', '%'}, {0x23, '6', '^'}, {0x24, '7', '&'}, {0x25, '8', '*'},
	{0x26, '9', '('}, {0x27, '0', ')'},
	{0x28, '\n', '\n'}, {0x2a, '\b', '\b'}, {0x2b, '\t', '\t'},
	{0x2c, ' ', ' '}, {0x2d, '-', '_'}, {0x2e, '=', '+'}, {0x2f, '[', '{'},
	{0x30, ']', '}'}, {0x31, '\\', '|'}, {0x33, ';', ':'}, {0x34, '\'', '"'},
	{0x35, '`', '~'}, {0x36, ',', '<'}, {0x37, '.', '>'}, {0x38, '/', '?'},
};

int ones_hid_keymap_ascii(uint8_t usage, bool shift, char *out) {
	if (!out) return 0;
	for (unsigned i = 0; i < sizeof(hid_keymap) / sizeof(hid_keymap[0]);
			i++) {
		if (hid_keymap[i].usage != usage) continue;
		*out = shift ? hid_keymap[i].shifted : hid_keymap[i].base;
		return 1;
	}
	return 0;
}
