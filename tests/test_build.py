"""构建边界的反向证人；临时快照不修改正常ABI输入。"""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKER = json.loads((ROOT / "out/build/manifest.json").read_text())["packer"]["path"]

class BuildBoundaryTests(unittest.TestCase):
    def test_missing_public_header_cannot_fall_back_to_zero(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            abi = directory / "abi"
            shutil.copytree(ROOT / "out/abi-initial", abi)
            (abi / "include/zero/experimental/clock.h").unlink()
            manifest = json.loads((abi / "manifest.json").read_text())
            del manifest["headers"]["zero/experimental/clock.h"]
            (abi / "manifest.json").write_text(json.dumps(manifest))
            output = directory / "build"
            result = subprocess.run([sys.executable, str(ROOT / "tools/build.py"),
                "--abi", str(abi), "--packer", PACKER,
                "--output", str(output)], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("zero/experimental/clock.h", (output / "build.log").read_text())
            self.assertIn("No such file or directory", (output / "build.log").read_text())
            self.assertFalse((output / "root.bnd").exists())

    def test_modified_public_header_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            abi = directory / "abi"
            shutil.copytree(ROOT / "out/abi-initial", abi)
            with (abi / "include/zero/experimental/clock.h").open("a") as stream:
                stream.write("\n/* identity mutation */\n")
            result = subprocess.run([sys.executable, str(ROOT / "tools/build.py"),
                "--abi", str(abi), "--packer", PACKER,
                "--output", str(directory / "build")], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("ABI snapshot identity mismatch", result.stderr)
            self.assertFalse((directory / "build").exists())

    def test_used_unregistered_public_header_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            abi = directory / "abi"
            shutil.copytree(ROOT / "out/abi-process", abi)
            manifest = json.loads((abi / "manifest.json").read_text())
            del manifest["headers"]["zero/experimental/execution.h"]
            (abi / "manifest.json").write_text(json.dumps(manifest))
            header = abi / "include/zero/experimental/execution.h"
            header.write_text(header.read_text() + '\n/* 未登记输入已变更 */\n')
            result = subprocess.run([sys.executable, str(ROOT / "tools/build.py"),
                "--abi", str(abi), "--packer", PACKER,
                "--output", str(directory / "build"), "--program", "child-wait"],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("undeclared ABI snapshot header", result.stderr + result.stdout)

    def test_child_only_private_header_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            root = directory / "ones"
            for module in ("runtime", "init", "tests/process_probe"):
                shutil.copytree(ROOT / module, root / module)
            (root / "tools").mkdir()
            shutil.copy2(ROOT / "tools/build.py", root / "tools/build.py")
            source = root / "tests/process_probe/src/child.c"
            source.write_text('#include "fixture_private.h"\n' + source.read_text())
            (source.parent / "fixture_private.h").write_text('/* 未声明的测试输入 */\n')
            result = subprocess.run([sys.executable, str(root / "tools/build.py"),
                "--abi", str(ROOT / "out/abi-process"), "--packer", PACKER,
                "--output", str(directory / "build"), "--program", "child-wait"],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("undeclared include dependency", result.stderr)
            self.assertIn("fixture_private.h", result.stderr)
            # 只修改临时clone的gate，证明该证人确实依赖child TU审计。
            script = root / "tools/build.py"
            script.write_text(script.read_text().replace(
                'dependency_pairs.append((child["objects"][0], child["sources"][0]))',
                'pass  # mutation: omit child audit'))
            mutant = subprocess.run([sys.executable, str(script),
                "--abi", str(ROOT / "out/abi-process"), "--packer", PACKER,
                "--output", str(directory / "mutant"), "--program", "child-wait"],
                capture_output=True, text=True)
            self.assertEqual(mutant.returncode, 0, mutant.stderr)

if __name__ == "__main__":
    unittest.main()
