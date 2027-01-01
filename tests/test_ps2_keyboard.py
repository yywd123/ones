"""host 跑键盘上游客：事件顺序、交付失败后的补发、未知键不算错误。

guest 侧只证明"事件能跨进程"，这里证明"交付失败时客户端不会永久卡键"。
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "keyboard.h"
#include <assert.h>
#include <string.h>

typedef struct sink_state {
    unsigned calls;
    /* 从第 fail_from 次调用起失败；0 = 不失败。 */
    unsigned fail_from;
    ones_ps2_event_t events[8];
    unsigned count;
} sink_state_t;

static int sink(void *context, const ones_ps2_event_t *event)
{
    sink_state_t *state = context;
    state->calls++;
    if (state->fail_from && state->calls >= state->fail_from)
        return -1;
    if (state->count < 8) state->events[state->count++] = *event;
    return 0;
}

static unsigned count_code(const sink_state_t *state, uint16_t code,
        uint16_t flags)
{
    unsigned matched = 0;
    for (unsigned i = 0; i < state->count; i++)
        if (state->events[i].code == code
            && (state->events[i].flags & flags) == flags)
            matched++;
    return matched;
}

int main(void)
{
    ones_ps2_keyboard_t keyboard = {0};
    sink_state_t state = {0};

    /* 1. make → press 事件，序号从 0 开始。 */
    assert(ones_ps2_keyboard_byte(&keyboard, 0x1c, sink, &state) == 1);
    assert(state.count == 1 && state.events[0].code == 0x04
        && state.events[0].kind == ONES_PS2_EVENT_KIND_KEY
        && state.events[0].flags == ONES_PS2_EVENT_PRESSED
        && state.events[0].sequence == 0 && state.events[0].dropped == 0);
    /* 2. break 前缀不产生事件。 */
    assert(ones_ps2_keyboard_byte(&keyboard, 0xf0, sink, &state) == 0);
    assert(state.count == 1);
    /* 3. break → release 事件，序号递增。 */
    assert(ones_ps2_keyboard_byte(&keyboard, 0x1c, sink, &state) == 1);
    assert(state.count == 2 && state.events[1].flags == 0
        && state.events[1].sequence == 1);
    /* 4. 任何键码都产事件：0x32（m）以前被白名单吃掉，现在必须出来。 */
    assert(ones_ps2_keyboard_byte(&keyboard, 0x32, sink, &state) == 1);
    assert(state.count == 3 && state.events[2].code == 0x05
        && state.events[2].flags == ONES_PS2_EVENT_PRESSED);
    /* 扩展键：0xE0 前缀后是 0x100|byte。 */
    assert(ones_ps2_keyboard_byte(&keyboard, 0xe0, sink, &state) == 0);
    assert(ones_ps2_keyboard_byte(&keyboard, 0x4d, sink, &state) == 1);
    assert(state.count == 4 && state.events[3].code == 0xe4);

    /* 5. release 交付失败 → 下一次喂字节先补发 synthesized release。 */
    memset(&keyboard, 0, sizeof(keyboard));
    memset(&state, 0, sizeof(state));
    state.fail_from = 2;
    assert(ones_ps2_keyboard_byte(&keyboard, 0x1c, sink, &state) == 1);
    assert(state.count == 1 && keyboard.dropped == 0);
    assert(ones_ps2_keyboard_byte(&keyboard, 0xf0, sink, &state) == 0);
    assert(ones_ps2_keyboard_byte(&keyboard, 0x1c, sink, &state) < 0);
    assert(keyboard.dropped == 1 && keyboard.unreliable == 1);
    state.fail_from = 0;
    assert(ones_ps2_keyboard_resync(&keyboard, sink, &state) == 0);
    assert(count_code(&state, 0x04, ONES_PS2_EVENT_SYNTHESIZED) == 1);
    assert(keyboard.unreliable == 0);
    assert(keyboard.delivered[0x04 >> 3] == 0);

    /* 6. 补发也失败时键留在表里，下一次 resync 继续试。 */
    memset(&keyboard, 0, sizeof(keyboard));
    memset(&state, 0, sizeof(state));
    assert(ones_ps2_keyboard_byte(&keyboard, 0x1c, sink, &state) == 1);
    state.fail_from = 2;
    assert(ones_ps2_keyboard_resync(&keyboard, sink, &state) < 0);
    assert((keyboard.delivered[0x04 >> 3] >> (0x04 & 7)) & 1);
    state.fail_from = 0;
    assert(ones_ps2_keyboard_resync(&keyboard, sink, &state) == 0);
    assert(((keyboard.delivered[0x04 >> 3] >> (0x04 & 7)) & 1) == 0);

    /* 7. 交付失败的 press 不得让客户端"以为按着"。 */
    memset(&keyboard, 0, sizeof(keyboard));
    memset(&state, 0, sizeof(state));
    state.fail_from = 1;
    assert(ones_ps2_keyboard_byte(&keyboard, 0x1c, sink, &state) < 0);
    state.fail_from = 0;
    assert(ones_ps2_keyboard_resync(&keyboard, sink, &state) == 0);
    assert(count_code(&state, 0x04, ONES_PS2_EVENT_SYNTHESIZED) == 0);
    return 0;
}
'''


class Ps2KeyboardTests(unittest.TestCase):
    def test_event_flow_and_resync(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "harness.c").write_text(HARNESS)
            for compiler in ("gcc", "clang"):
                with self.subTest(compiler=compiler):
                    binary = root / ("keyboard-" + compiler)
                    compiled = subprocess.run(
                        [compiler, "-std=gnu2x", "-O1", "-Wall", "-Wextra",
                         "-Werror", "-fsanitize=undefined",
                         "-fno-sanitize-recover=all",
                         "-I" + str(ROOT / "drivers/ps2/src"),
                         "-I" + str(ROOT / "drivers/input/src"),
                         "-I" + str(ROOT / "drivers/input/src"),
                         str(root / "harness.c"),
                         str(ROOT / "drivers/ps2/src/keyboard.c"),
                         str(ROOT / "drivers/ps2/src/decode.c"),
                         str(ROOT / "drivers/ps2/src/keymap_set2_to_hid.c"),
                         "-o", str(binary)],
                        capture_output=True, text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    run = subprocess.run([str(binary)], capture_output=True,
                                         text=True)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
