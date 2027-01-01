"""host运行同一私有字节解析器；不替代控制器、IRQ或guest验收。"""
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[1]

class Ps2Tests(unittest.TestCase):
    def test_set2_sequences(self):
        source = r'''
#include "decode.h"
#include <assert.h>
int main(void) {
    struct ps2_keyboard k = {0}; struct ps2_key e;
    assert(ps2_key_byte(&k, 0x1c, &e) == 1 && e.code == 0x1c && e.pressed);
    assert(ps2_key_byte(&k, 0xf0, &e) == 0);
    assert(ps2_key_byte(&k, 0x1c, &e) == 1 && !e.pressed);
    assert(ps2_key_byte(&k, 0xe0, &e) == 0);
    assert(ps2_key_byte(&k, 0xf0, &e) == 0);
    assert(ps2_key_byte(&k, 0x75, &e) == 1 && e.code == 0x175 && !e.pressed);
    assert(ps2_key_byte(&k, 0xe0, &e) == 0);
    assert(ps2_key_byte(&k, 0xfa, &e) == -1);
    assert(ps2_key_byte(&k, 0x1c, &e) == 1 && e.code == 0x1c);
    assert(ps2_key_byte(&k, 0xf0, &e) == 0);
    assert(ps2_key_byte(&k, 0xf0, &e) == -1);
    assert(ps2_key_byte(&k, 0x1c, &e) == 1 && e.pressed);
    assert(ps2_key_byte(&k, 0xe1, &e) == -1);
    assert(ps2_key_byte(&k, 0x14, &e) == 0);
    assert(ps2_key_byte(&k, 0x77, &e) == 0);
    assert(ps2_key_byte(&k, 0xe1, &e) == 0);
    assert(ps2_key_byte(&k, 0xf0, &e) == 0);
    assert(ps2_key_byte(&k, 0x14, &e) == 0);
    assert(ps2_key_byte(&k, 0xf0, &e) == 0);
    assert(ps2_key_byte(&k, 0x77, &e) == 0);
    assert(ps2_key_byte(&k, 0x1c, &e) == 1 && e.code == 0x1c);
    ps2_keyboard_reset(&k);
    assert(ps2_key_byte(&k, 0, &e) == -1);
    /* 每个首字节后显式reset都不得污染下一份合法输入。 */
    for (unsigned b = 0; b < 256; ++b) {
        ps2_keyboard_reset(&k);
        (void)ps2_key_byte(&k, b, &e);
        ps2_keyboard_reset(&k);
        assert(ps2_key_byte(&k, 0x1c, &e) == 1 && e.code == 0x1c && e.pressed);
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as d:
            p = Path(d); (p/'test.c').write_text(source)
            for compiler in ('gcc', 'clang'):
                with self.subTest(compiler=compiler):
                    compiled = subprocess.run([compiler,'-std=c11','-Wall','-Wextra','-Werror',
                        '-fsanitize=undefined','-fno-sanitize-recover=all',
                        '-I'+str(ROOT/'drivers/ps2/src'), '-I'+str(ROOT/'drivers/input/src'), str(p/'test.c'),
                        str(ROOT/'drivers/ps2/src/decode.c'), '-o', str(p/'test')],capture_output=True,text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    run = subprocess.run([str(p/'test')],capture_output=True,text=True)
                    self.assertEqual(run.returncode, 0, run.stderr)

    ADAPTER = r'''
#include <stdint.h>
#include <assert.h>
#include "ps2_capability.h"

/* 记录适配层真正发出的 syscall。 */
static uint64_t last_handle, last_offset, last_width, last_value;
static unsigned calls;
static int64_t fake_result;

int64_t zero_syscall6(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
        uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)number; (void)a4; (void)a5;
    calls++;
    last_handle = a0;
    last_offset = a1;
    last_width = a2;
    last_value = a3;
    return fake_result;
}

int main(void)
{
    ones_ps2_capability_io_t context = {
        .data_handle = 0x11, .status_handle = 0x22,
        .data_port = 0x60, .status_port = 0x64,
    };
    ones_ps2_io_ops_t ops;
    ones_ps2_capability_ops(&context, &ops);
    uint8_t byte = 0;

    fake_result = 0x1c;
    assert(ops.read(0x60, &byte, ops.context) == 0 && byte == 0x1c);
    assert(calls == 1 && last_handle == 0x11 && last_offset == 0 && last_width == 1);

    fake_result = 0x01;
    assert(ops.read(0x64, &byte, ops.context) == 0 && byte == 0x01);
    assert(calls == 2 && last_handle == 0x22);

    fake_result = 0;
    assert(ops.write(0x64, 0xfe, ops.context) == 0);
    assert(calls == 3 && last_handle == 0x22 && last_offset == 0
        && last_width == 1 && last_value == 0xfe);

    calls = 0;
    assert(ops.read(0x70, &byte, ops.context) != 0 && calls == 0);
    assert(ops.write(0x70, 0, ops.context) != 0 && calls == 0);

    fake_result = -13;
    assert(ops.read(0x60, &byte, ops.context) < 0);
    fake_result = -13;
    assert(ops.write(0x60, 0, ops.context) < 0);
    return 0;
}
'''

    def test_capability_adapter(self):
        """适配层只按端口选 handle；未知端口不发 syscall。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "harness.c").write_text(self.ADAPTER)
            for compiler in ("gcc", "clang"):
                with self.subTest(compiler=compiler):
                    binary = root / ("adapter-" + compiler)
                    compiled = subprocess.run(
                        [compiler, "-std=gnu2x", "-O1", "-Wall", "-Wextra",
                         "-Werror",
                         "-I" + str(ROOT / "drivers/ps2/src"),
                         "-I" + str(ROOT / "drivers/input/src"),
                         "-I" + str(ROOT / "out/abi-device/include"),
                         str(root / "harness.c"),
                         str(ROOT / "drivers/ps2/src/ps2_capability.c"),
                         "-o", str(binary)],
                        capture_output=True, text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    run = subprocess.run([str(binary)], capture_output=True,
                                         text=True)
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
