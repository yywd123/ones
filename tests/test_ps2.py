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
                        '-I'+str(ROOT/'drivers/ps2/src'), str(p/'test.c'),
                        str(ROOT/'drivers/ps2/src/decode.c'), '-o', str(p/'test')],capture_output=True,text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    run = subprocess.run([str(p/'test')],capture_output=True,text=True)
                    self.assertEqual(run.returncode, 0, run.stderr)
