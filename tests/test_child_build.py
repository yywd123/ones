"""独立子程序构建证人；guest语义仍需联合执行验证。"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class ChildBuildTests(unittest.TestCase):
    def test_device_probe_build(self):
        packer = json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
                '--abi', str(ROOT / 'out/abi-device'), '--packer', packer,
                '--output', directory, '--program', 'device-probe'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads((Path(directory)/'manifest.json').read_text())['program'], 'device-probe')

    def test_bad_rights_fixture_build(self):
        packer = json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
                '--abi', str(ROOT / 'out/abi-ipc'), '--packer', packer,
                '--output', directory, '--program', 'ipc-probe', '--bad-rights'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(json.loads((Path(directory)/'manifest.json').read_text())['bad_rights'])


    def test_ipc_probe_build(self):
        packer = json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
                '--abi', str(ROOT / 'out/abi-ipc'), '--packer', packer,
                '--output', directory, '--program', 'ipc-probe'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads((Path(directory)/'manifest.json').read_text())['program'], 'ipc-probe')

    def test_ipc_peer_death_build(self):
        packer = json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
                '--abi', str(ROOT / 'out/abi-ipc'), '--packer', packer,
                '--output', directory, '--program', 'ipc-probe', '--peer-death'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            manifest = json.loads((Path(directory)/'manifest.json').read_text())
            self.assertTrue(manifest['peer_death'])

    def test_ps2_claim_build(self):
        packer = json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
                '--abi', str(ROOT / 'out/abi-device'), '--packer', packer,
                '--output', directory, '--program', 'ps2-probe'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            manifest = json.loads((Path(directory)/'manifest.json').read_text())
            self.assertEqual(manifest['program'], 'ps2-probe')
            self.assertIn('child.bin', manifest['artifacts'])
            # child 链接生产控制器状态机与 PIO 适配层，仍须落在 probe 预算内。
            self.assertLessEqual((Path(directory) / 'child.bin').stat().st_size, 4096)

    def test_child_wait_build_has_separate_payload(self):
        packer = json.loads((ROOT / 'out/build/manifest.json').read_text())['packer']['path']
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, str(ROOT / 'tools/build.py'),
                '--abi', str(ROOT / 'out/abi-process'), '--packer', packer,
                '--output', directory, '--program', 'child-wait'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            manifest = json.loads((Path(directory) / 'manifest.json').read_text())
            self.assertIn('child.bin', manifest['artifacts'])
            self.assertTrue((Path(directory) / 'child.bin').stat().st_size > 0)
