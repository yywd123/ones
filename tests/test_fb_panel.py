"""fb-panel：交互式显存面板的构建面。

fb-probe 的断言与红证人在 tests/test_child_build.py；这里只守面板自己的形状：
没有 guest 子进程、主源真的是 fb_panel/src/main.c、`--expect-no-mouse` 不外溢。
"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FbPanelBuildTests(unittest.TestCase):
    def packer(self):
        return json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']

    def build(self, program, output, *extra):
        return subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
            '--abi', str(ROOT / 'out/abi-device'), '--packer', self.packer(),
            '--output', str(output), '--program', program, *extra],
            capture_output=True, text=True)

    def test_panel_builds_without_guest_child(self):
        with tempfile.TemporaryDirectory() as directory:
            panel = Path(directory) / 'panel'
            result = self.build('fb-panel', panel)
            self.assertEqual(result.returncode, 0, result.stderr)
            manifest = json.loads((panel / 'manifest.json').read_text())
            self.assertEqual(manifest['program'], 'fb-panel')
            # 面板没有 guest 子进程：主循环在 root 里，永不退出。
            self.assertNotIn('child.bin', manifest['artifacts'])
            self.assertFalse((panel / 'child.bin').exists())
            # 漏掉 build.py 的程序分支时构建仍会绿（链接的是 init main），所以按源文件钉。
            self.assertIn('tests/fb_panel/src/main.c', manifest['sources'])
            self.assertIn('drivers/ps2/src/keyboard.c', manifest['sources'])
            self.assertIn('drivers/ps2/src/decode.c', manifest['sources'])
            # 点阵表是生成物，经 declared_private 声明；没有声明时 include 审计会让
            # 构建失败（这里绿灯就等于它仍被审计覆盖，而不是被静默放过）。
            self.assertTrue((ROOT / 'tests/fb_probe/src/font8x16.h').is_file())

    def test_panel_and_probe_are_different_images(self):
        with tempfile.TemporaryDirectory() as directory:
            panel, probe = Path(directory) / 'panel', Path(directory) / 'probe'
            self.assertEqual(self.build('fb-panel', panel).returncode, 0)
            self.assertEqual(self.build('fb-probe', probe).returncode, 0)
            self.assertNotEqual((panel / 'root.bnd').read_bytes(),
                                (probe / 'root.bnd').read_bytes())
            self.assertGreater((panel / 'init.elf').stat().st_size, 0)

    def test_expect_no_mouse_stays_fb_probe_only(self):
        with tempfile.TemporaryDirectory() as directory:
            result = self.build('fb-panel', directory, '--expect-no-mouse')
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('--expect-no-mouse requires fb-probe', result.stderr)


if __name__ == '__main__':
    unittest.main()
