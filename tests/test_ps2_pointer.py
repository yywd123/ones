"""host 运行三字节鼠标包解析器：对齐、溢出、空包与符号。

不替代 guest 硬件验证：这里证明的是"字节流 → 事件"的判决规则不会把
半包/错位包当成移动，也不会把空包当成事件。
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "pointer.h"
#include <assert.h>
#include <string.h>

typedef struct recorder {
    unsigned events;
    unsigned failures;
    int fail_from;
    ones_ps2_event_t last;
} recorder_t;

static int record(void *opaque, const ones_ps2_event_t *event)
{
    recorder_t *recorder = opaque;
    if (recorder->fail_from && recorder->events + 1u >= (unsigned)recorder->fail_from) {
        recorder->failures++;
        return -1;
    }
    recorder->last = *event;
    recorder->events++;
    return 0;
}

static int feed(ones_ps2_pointer_t *pointer, recorder_t *recorder,
        const uint8_t *bytes, unsigned count)
{
    int last = 0;
    for (unsigned i = 0; i < count; i++)
        last = ones_ps2_pointer_byte(pointer, bytes[i], record, recorder);
    return last;
}

int main(void)
{
    ones_ps2_pointer_t pointer = {0};
    recorder_t recorder = {0};

    /* 1. 向右 8 像素：包首 0x08，byte1 = 8，byte2 = 0。 */
    uint8_t right[] = { 0x08, 0x08, 0x00 };
    assert(feed(&pointer, &recorder, right, 3) == 1);
    assert(recorder.events == 1);
    assert(recorder.last.kind == ONES_PS2_EVENT_KIND_POINTER);
    assert(recorder.last.dx == 8 && recorder.last.dy == 0);
    assert(recorder.last.buttons == 0 && recorder.last.flags == 0);

    /* 2. 半包不产事件。 */
    uint8_t partial[] = { 0x08, 0x04 };
    assert(feed(&pointer, &recorder, partial, 2) == 0);
    assert(recorder.events == 1);

    /* 3. 补齐后按同一包结算（不是从半包重新对齐）。 */
    uint8_t rest[] = { 0x00 };
    assert(feed(&pointer, &recorder, rest, 1) == 1);
    assert(recorder.events == 2 && recorder.last.dx == 4);

    /* 4. 左键按下 + 向左 2：byte0 = 0x08 | 0x01 | 0x10，byte1 = -2。 */
    uint8_t left[] = { 0x09 | 0x10, 0xfe, 0x00 };
    assert(feed(&pointer, &recorder, left, 3) == 1);
    assert(recorder.last.buttons == ONES_PS2_BUTTON_LEFT);
    assert(recorder.last.dx == -2 && recorder.last.dy == 0);

    /* 5. Y 轴：0x20 是 Y 符号位，0xff 是 -1；这一包没有按键位。 */
    uint8_t up[] = { 0x08 | 0x20, 0x00, 0xff };
    assert(feed(&pointer, &recorder, up, 3) == 1);
    assert(recorder.last.dy == -1 && recorder.last.dx == 0);
    assert(recorder.last.buttons == 0);

    /* 6. 空包（无位移、无按键变化）不产事件。 */
    unsigned before = recorder.events;
    uint8_t empty[] = { 0x08, 0x00, 0x00 };
    assert(feed(&pointer, &recorder, empty, 3) == 0);
    assert(recorder.events == before);

    /* 7. 失步字节（bit3 为 0）丢弃并重新对齐，不污染后面的包。 */
    uint8_t desync[] = { 0x07, 0x08, 0x08, 0x00 };
    assert(feed(&pointer, &recorder, desync, 4) == 1);
    assert(recorder.events == before + 1 && recorder.last.dx == 8);

    /* 8. 溢出包整包丢弃：位移不可信。 */
    pointer = (ones_ps2_pointer_t){0};
    recorder = (recorder_t){0};
    uint8_t overflow[] = { 0x08 | 0x40, 0x7f, 0x00 };
    assert(feed(&pointer, &recorder, overflow, 3) == 0);
    assert(recorder.events == 0 && pointer.dropped == 1);
    /* 溢出之后下一包仍然可以正常解析。 */
    assert(feed(&pointer, &recorder, right, 3) == 1 && recorder.events == 1);

    /* 9. 交付失败：事件丢弃、计入 dropped、buttons 仍然跟着硬件走。 */
    pointer = (ones_ps2_pointer_t){0};
    recorder = (recorder_t){0};
    recorder.fail_from = 1;
    assert(feed(&pointer, &recorder, right, 3) == -1);
    assert(recorder.events == 0 && recorder.failures == 1);
    assert(pointer.dropped == 1 && pointer.buttons == 0);
    /* 交付恢复后序列号从 0 起，不因一次失败跳号。 */
    recorder.fail_from = 0;
    assert(feed(&pointer, &recorder, right, 3) == 1);
    assert(recorder.last.sequence == 0);
    return 0;
}
'''


class Ps2PointerTests(unittest.TestCase):
    def test_pointer_packets(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "harness.c").write_text(HARNESS)
            for compiler in ("gcc", "clang"):
                binary = root / ("harness-" + compiler)
                subprocess.run(
                    [compiler, "-std=gnu2x", "-O1", "-Wall", "-Wextra", "-Werror",
                     "-I", str(ROOT / "drivers/ps2/src"),
                         "-I", str(ROOT / "drivers/input/src"),
                     str(root / "harness.c"),
                     str(ROOT / "drivers/ps2/src/pointer.c"),
                     "-o", str(binary)],
                    check=True, timeout=120)
                subprocess.run([str(binary)], check=True, timeout=120)


if __name__ == "__main__":
    unittest.main()
