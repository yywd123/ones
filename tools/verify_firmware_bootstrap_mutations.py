#!/usr/bin/env python3
"""复用显式host artifact，隔离破坏bootstrap接线；不以崩溃作为负证。"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RUNNER = Path("tools/verify_firmware_bootstrap.py")
MODEL = Path("services/firmware_service/src/table_directory.py")
MUTATIONS = (
    ("skip_namespace", "namespace = library.uacpi_namespace_load()", "namespace = None"),
    ("skip_private_write", 'for path in (b"\\\\ANSW", b"\\\\COPY", b"\\\\HWRD"):',
     'for path in (b"\\\\ANSW", b"\\\\HWRD"):'),
    ("unknown_address_alias", "return None\n    callback = callback_type(resolve)",
     "return ctypes.addressof(backing[0x4000])\n    callback = callback_type(resolve)"),
)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--artifacts", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    artifacts = args.artifacts.resolve()
    output = args.output.resolve()
    if output.exists():
        parser.error("output must not exist")
    evidence_input = json.loads((artifacts / "evidence.json").read_text())
    if evidence_input.get("passed") is not True:
        parser.error("bootstrap input must have passed")
    for name in ("namespace.aml", "libbootstrap.so"):
        if digest(artifacts / name) != evidence_input["artifacts"][name]:
            parser.error("artifact identity mismatch: " + name)
    # 复用产物只在全部构建输入仍匹配时成立，不能给另一个工作树补负证。
    for path, expected in evidence_input["inputs"].items():
        if digest(Path(path)) != expected:
            parser.error("build input changed: " + path)
    output.mkdir(parents=True)
    source = (ROOT / RUNNER).read_text()
    evidence = {"scope": "host-bootstrap-isolated-mutations", "python": sys.version,
                "inputs": {str(p): digest(p) for p in
                           (ROOT / RUNNER, ROOT / MODEL, Path(__file__).resolve(),
                            artifacts / "evidence.json", artifacts / "libbootstrap.so",
                            artifacts / "namespace.aml")}, "runs": []}
    ok = True
    for name, old, new in (("green", "", ""), *MUTATIONS):
        if name != "green" and source.count(old) != 1:
            raise ValueError("mutation is not unique: " + name)
        with tempfile.TemporaryDirectory() as temporary:
            clone = Path(temporary)
            (clone / RUNNER).parent.mkdir(parents=True)
            (clone / MODEL).parent.mkdir(parents=True)
            shutil.copy2(ROOT / MODEL, clone / MODEL)
            mutant = source if name == "green" else source.replace(old, new)
            (clone / RUNNER).write_text(mutant)
            probe = (
                "import ctypes, importlib.util, json, pathlib, sys; "
                "spec=importlib.util.spec_from_file_location('bootstrap',sys.argv[1]); "
                "module=importlib.util.module_from_spec(spec); spec.loader.exec_module(module); "
                "result=module.exercise(ctypes.CDLL(sys.argv[2]),pathlib.Path(sys.argv[3]).read_bytes(),mode='normal'); "
                "print(json.dumps(result)); sys.exit(0 if result['passed'] else 1)"
            )
            argv = [sys.executable, "-B", "-c", probe, str(clone / RUNNER),
                    str(artifacts / "libbootstrap.so"), str(artifacts / "namespace.aml")]
            try:
                run = subprocess.run(argv, capture_output=True, text=True, timeout=30)
                result = json.loads(run.stdout)
                if name == "green":
                    observed = run.returncode == 0 and result["passed"] is True
                else:
                    observed = run.returncode == 1 and result["passed"] is False
                    if name == "skip_namespace":
                        observed &= result["namespace_status"] is None and not result["evaluations"]
                    elif name == "skip_private_write":
                        observed &= all(e["path"] != "\\COPY" for e in result["evaluations"])
                    elif name == "unknown_address_alias":
                        observed &= result["evaluations"][-1]["path"] == "\\HWRD"
                        observed &= result["evaluations"][-1]["status"] == 0
                record = {"name": name, "exit_code": run.returncode, "result": result,
                          "stderr": run.stderr, "expected_observed": bool(observed)}
            except (subprocess.TimeoutExpired, json.JSONDecodeError) as error:
                observed = False
                record = {"name": name, "expected_observed": False,
                          "infrastructure_failure": str(error)}
            record["mutant_sha256"] = hashlib.sha256(mutant.encode()).hexdigest()
            evidence["runs"].append(record)
            ok &= observed
            evidence["passed"] = bool(ok)
            (output / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n")
            print(name, "expected_observed=" + str(bool(observed)))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
