"""host 跑键义映射：每个声明的码都要落到预期字符，未声明的码不产出。

这一层是**消费者侧**语义（decoder 只分帧），所以用 host 表驱动最合适：
真机上按错一个键的成本远高于这里列出 50 行期望。
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "keymap.h"
#include <stdio.h>

static int failures;

static void expect(uint16_t code, int shift, char wanted) {
    char got = 0;
    int produced = ones_ps2_keymap_ascii(code, shift != 0, &got);
    if (produced != 1 || got != wanted) {
        printf("FAIL code=0x%02x shift=%d produced=%d got=%d wanted=%d\n",
               code, shift, produced, (int)got, (int)wanted);
        failures++;
    }
}

static void expect_none(uint16_t code) {
    char got = 0;
    if (ones_ps2_keymap_ascii(code, 0, &got) || ones_ps2_keymap_ascii(code, 1, &got)) {
        printf("FAIL code=0x%02x should produce nothing\n", code);
        failures++;
    }
}

int main(void) {
    /* 全字母 a..z：set2 make code 与 ASCII 一一对应 */
    static const struct { uint16_t code; char lower; char upper; } letters[] = {
        {0x14, 'q', 'Q'}, {0x1d, 'z', 'Z'}, {0x16, 's', 'S'}, {0x04, 'a', 'A'},
        {0x1a, 'w', 'W'}, {0x06, 'c', 'C'}, {0x1b, 'x', 'X'}, {0x07, 'd', 'D'},
        {0x08, 'e', 'E'}, {0x19, 'v', 'V'}, {0x09, 'f', 'F'}, {0x17, 't', 'T'},
        {0x15, 'r', 'R'}, {0x11, 'n', 'N'}, {0x05, 'b', 'B'}, {0x0b, 'h', 'H'},
        {0x0a, 'g', 'G'}, {0x1c, 'y', 'Y'}, {0x10, 'm', 'M'}, {0x0d, 'j', 'J'},
        {0x18, 'u', 'U'}, {0x0e, 'k', 'K'}, {0x0c, 'i', 'I'}, {0x12, 'o', 'O'},
        {0x0f, 'l', 'L'}, {0x13, 'p', 'P'},
    };
    for (unsigned i = 0; i < sizeof(letters) / sizeof(letters[0]); i++) {
        expect(letters[i].code, 0, letters[i].lower);
        expect(letters[i].code, 1, letters[i].upper);
    }

    /* 数字与上档符号 */
    static const struct { uint16_t code; char digit; char symbol; } digits[] = {
        {0x1e, '1', '!'}, {0x1f, '2', '@'}, {0x20, '3', '#'}, {0x21, '4', '$'},
        {0x22, '5', '%'}, {0x23, '6', '^'}, {0x24, '7', '&'}, {0x25, '8', '*'},
        {0x26, '9', '('}, {0x27, '0', ')'},
    };
    for (unsigned i = 0; i < sizeof(digits) / sizeof(digits[0]); i++) {
        expect(digits[i].code, 0, digits[i].digit);
        expect(digits[i].code, 1, digits[i].symbol);
    }

    /* 控制键与标点 */
    expect(0x2c, 0, ' ');
    expect(0x28, 0, '\n');
    expect(0x2a, 0, '\b');
    expect(0x2b, 0, '\t');
    expect(0x2d, 1, '_');
    expect(0x36, 1, '<');
    expect(0x37, 1, '>');
    expect(0x33, 1, ':');
    expect(0x34, 1, '"');

    /* shift 自身不是字符；修饰键与未声明码不得产出 */
    if (!ones_ps2_keymap_is_shift(0xe1) || !ones_ps2_keymap_is_shift(0xe5)) {
        printf("FAIL shift detection\n");
        failures++;
    }
    if (ones_ps2_keymap_is_shift(0x04)) {
        printf("FAIL 'a' treated as shift\n");
        failures++;
    }
    expect_none(0xe1);
    expect_none(0xe5);
    expect_none(0xe0);   /* ctrl */
    expect_none(0x29);   /* esc */
    expect_none(0x39);   /* caps */
    expect_none(0xff);

    printf("failures=%d\n", failures);
    return failures != 0;
}
'''


class KeymapTests(unittest.TestCase):
    def test_keymap_table(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            harness = work_path / "keymap_harness.c"
            harness.write_text(HARNESS)
            binary = work_path / "keymap_harness"
            compile_result = subprocess.run(
                ["cc", "-std=c23", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ROOT / "drivers/ps2/src"),
                 str(harness), str(ROOT / "drivers/ps2/src/keymap.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("failures=0", run.stdout)


if __name__ == "__main__":
    unittest.main()
