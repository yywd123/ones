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
        {0x15, 'q', 'Q'}, {0x1a, 'z', 'Z'}, {0x1b, 's', 'S'}, {0x1c, 'a', 'A'},
        {0x1d, 'w', 'W'}, {0x21, 'c', 'C'}, {0x22, 'x', 'X'}, {0x23, 'd', 'D'},
        {0x24, 'e', 'E'}, {0x2a, 'v', 'V'}, {0x2b, 'f', 'F'}, {0x2c, 't', 'T'},
        {0x2d, 'r', 'R'}, {0x31, 'n', 'N'}, {0x32, 'b', 'B'}, {0x33, 'h', 'H'},
        {0x34, 'g', 'G'}, {0x35, 'y', 'Y'}, {0x3a, 'm', 'M'}, {0x3b, 'j', 'J'},
        {0x3c, 'u', 'U'}, {0x42, 'k', 'K'}, {0x43, 'i', 'I'}, {0x44, 'o', 'O'},
        {0x4b, 'l', 'L'}, {0x4d, 'p', 'P'},
    };
    for (unsigned i = 0; i < sizeof(letters) / sizeof(letters[0]); i++) {
        expect(letters[i].code, 0, letters[i].lower);
        expect(letters[i].code, 1, letters[i].upper);
    }

    /* 数字与上档符号 */
    static const struct { uint16_t code; char digit; char symbol; } digits[] = {
        {0x16, '1', '!'}, {0x1e, '2', '@'}, {0x26, '3', '#'}, {0x25, '4', '$'},
        {0x2e, '5', '%'}, {0x36, '6', '^'}, {0x3d, '7', '&'}, {0x3e, '8', '*'},
        {0x46, '9', '('}, {0x45, '0', ')'},
    };
    for (unsigned i = 0; i < sizeof(digits) / sizeof(digits[0]); i++) {
        expect(digits[i].code, 0, digits[i].digit);
        expect(digits[i].code, 1, digits[i].symbol);
    }

    /* 控制键与标点 */
    expect(0x29, 0, ' ');
    expect(0x5a, 0, '\n');
    expect(0x66, 0, '\b');
    expect(0x0d, 0, '\t');
    expect(0x4e, 1, '_');
    expect(0x41, 1, '<');
    expect(0x49, 1, '>');
    expect(0x4c, 1, ':');
    expect(0x52, 1, '"');

    /* shift 自身不是字符；修饰键与未声明码不得产出 */
    if (!ones_ps2_keymap_is_shift(0x12) || !ones_ps2_keymap_is_shift(0x59)) {
        printf("FAIL shift detection\n");
        failures++;
    }
    if (ones_ps2_keymap_is_shift(0x1c)) {
        printf("FAIL 'a' treated as shift\n");
        failures++;
    }
    expect_none(0x12);
    expect_none(0x59);
    expect_none(0x14);   /* ctrl */
    expect_none(0x76);   /* esc */
    expect_none(0x58);   /* caps */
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
