#!/usr/bin/env python3
"""隔离clone逐项破坏host检查，保存green/red与输入身份；不修改正常源码。"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path("services/firmware_service/src/table_directory.py")
TEST = Path("tests/test_firmware_service.py")
MUTATIONS = (
    ("generation", "if generation is not None and generation != record.generation:",
     "if False:", "test_range_kind_and_generation_fail_closed"),
    ("kind", "if expected_kind is not None and expected_kind != record.kind:",
     "if False:", "test_range_kind_and_generation_fail_closed"),
    ("checksum", "if not _checksum_ok(table.data.tobytes()):",
     "if False:", "test_bad_reference_and_checksum_are_rejected"),
    ("orig_overlap", "if current.orig_base < previous.orig_base + previous.length:",
     "if False:", "test_original_overlap_and_metadata_mismatch"),
    ("complete_copy", "if len(view.data) != record.length or view.data != original.data:",
     "if False:", "test_ro_source_and_complete_copy_only"),
)


def run(command, *, cwd):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=120)
    return {"command": command, "exit_code": result.returncode,
            "stdout": result.stdout, "stderr": result.stderr}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error("evidence output must not exist")
    args.output.mkdir(parents=True)
    source = (ROOT / SOURCE).read_text()
    evidence = {"scope": "host-python-model-only", "python": sys.version,
                "inputs": {str(p): hashlib.sha256((ROOT / p).read_bytes()).hexdigest()
                           for p in (SOURCE, TEST, Path(__file__).relative_to(ROOT))},
                "runs": []}
    green = run([sys.executable, "-B", "-m", "unittest", "discover", "-s", "tests", "-v"], cwd=ROOT)
    evidence["runs"].append({"name": "green", **green})
    ok = green["exit_code"] == 0
    for name, old, new, case in MUTATIONS:
        if source.count(old) != 1:
            raise ValueError(f"mutation {name} is not unique")
        with tempfile.TemporaryDirectory() as temporary:
            clone = Path(temporary)
            (clone / SOURCE).parent.mkdir(parents=True)
            (clone / TEST).parent.mkdir(parents=True)
            shutil.copy2(ROOT / TEST, clone / TEST)
            (clone / SOURCE).write_text(source.replace(old, new))
            command = [sys.executable, "-B", "-m", "unittest",
                       "test_firmware_service.FirmwareTableDirectoryTests." + case, "-v"]
            result = run(command, cwd=clone / "tests")
            red = (result["exit_code"] == 1 and f"FAIL: {case}" in result["stderr"]
                   and "TableDirectoryError not raised" in result["stderr"])
            evidence["runs"].append({"name": name, "expected_red_observed": red,
                                      "mutant_sha256": hashlib.sha256((clone / SOURCE).read_bytes()).hexdigest(),
                                      **result})
            ok = ok and red
    evidence["passed"] = ok
    (args.output / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n")
    for result in evidence["runs"]:
        print(result["name"], "exit", result["exit_code"],
              "red=" + str(result.get("expected_red_observed", "not-applicable")))
    print("evidence:", args.output.resolve() / "evidence.json")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
