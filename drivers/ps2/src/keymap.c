#include "keymap.h"

/*
 * Set 2 make code → ASCII。Set 2 的字母/数字区**不是**连续码（1..6 是
 * 0x16/0x1e/0x26/0x25/0x2e/0x36，a..z 也散开），所以只能是显式表。
 * release 位由解析器剥掉，这里只认 make 码。
 */
typedef struct {
    uint16_t code;
    char base;
    char shifted;
} keymap_entry_t;

static const keymap_entry_t keymap[] = {
    /* 字母 */
    {0x15, 'q', 'Q'}, {0x1a, 'z', 'Z'}, {0x1b, 's', 'S'}, {0x1c, 'a', 'A'},
    {0x1d, 'w', 'W'}, {0x21, 'c', 'C'}, {0x22, 'x', 'X'}, {0x23, 'd', 'D'},
    {0x24, 'e', 'E'}, {0x2a, 'v', 'V'}, {0x2b, 'f', 'F'}, {0x2c, 't', 'T'},
    {0x2d, 'r', 'R'}, {0x31, 'n', 'N'}, {0x32, 'b', 'B'}, {0x33, 'h', 'H'},
    {0x34, 'g', 'G'}, {0x35, 'y', 'Y'}, {0x3a, 'm', 'M'}, {0x3b, 'j', 'J'},
    {0x3c, 'u', 'U'}, {0x42, 'k', 'K'}, {0x43, 'i', 'I'}, {0x44, 'o', 'O'},
    {0x4b, 'l', 'L'}, {0x4d, 'p', 'P'},
    /* 数字与同键上档符号 */
    {0x16, '1', '!'}, {0x1e, '2', '@'}, {0x26, '3', '#'}, {0x25, '4', '$'},
    {0x2e, '5', '%'}, {0x36, '6', '^'}, {0x3d, '7', '&'}, {0x3e, '8', '*'},
    {0x46, '9', '('}, {0x45, '0', ')'},
    /* 标点 */
    {0x4e, '-', '_'}, {0x55, '=', '+'}, {0x54, '[', '{'}, {0x5b, ']', '}'},
    {0x5d, '\\', '|'}, {0x4c, ';', ':'}, {0x52, '\'', '"'}, {0x41, ',', '<'},
    {0x49, '.', '>'}, {0x4a, '/', '?'}, {0x0e, '`', '~'},
    /* 控制键 */
    {0x29, ' ', ' '}, {0x5a, '\n', '\n'}, {0x66, '\b', '\b'}, {0x0d, '\t', '\t'},
};

bool ones_ps2_keymap_is_shift(uint16_t set2_code) {
    return set2_code == 0x12 || set2_code == 0x59;
}

int ones_ps2_keymap_ascii(uint16_t set2_code, bool shift, char *out) {
    if (!out) return 0;
    for (unsigned i = 0; i < sizeof(keymap) / sizeof(keymap[0]); i++) {
        if (keymap[i].code != set2_code) continue;
        *out = shift ? keymap[i].shifted : keymap[i].base;
        return 1;
    }
    return 0;
}
