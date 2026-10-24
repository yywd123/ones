#!/usr/bin/env python3
"""host 设备发现原型：uACPI 枚举 PNP0501 并产出候选字段；只读表。"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import verify_firmware_bootstrap as bootstrap
from table_directory import build_directory


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_snapshot(dsdt):
    entries = bootstrap.fixtures(dsdt)
    directory = build_directory(entries, generation=7)
    backing = {}
    for record in directory.records:
        view = directory.resolve(record.orig_base, record.length,
                                 expected_kind=record.kind, generation=7)
        data = (bytearray(view.data) if record.kind == "RSDP"
                else directory.copy_table(view))
        backing[record.orig_base] = (ctypes.c_ubyte * len(data)).from_buffer(data)
    return directory, backing


def run_producer(library, dsdt):
    directory, backing = build_snapshot(dsdt)
    callback_type = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_uint64,
                                     ctypes.c_size_t)

    def resolve(address, length):
        try:
            view = directory.resolve(address, length, generation=7)
            return (ctypes.addressof(backing[view.record.orig_base])
                    + address - view.record.orig_base)
        except Exception:
            return None

    callback = callback_type(resolve)
    library.ones_host_configure.argtypes = [ctypes.c_uint64, callback_type]
    library.ones_host_configure(0x1000, callback)
    library.ones_produce_com2.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
    library.ones_produce_com2.restype = ctypes.c_int
    buffer = ctypes.create_string_buffer(512)
    status = library.ones_produce_com2(buffer, len(buffer))
    library.uacpi_state_reset()
    return status, buffer.value.decode("utf-8", "replace")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cc", choices=("gcc", "clang"), default="gcc")
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists():
        parser.error("output must not exist")
    uacpi = ROOT / "third_party/uacpi"
    commit = subprocess.check_output(
        ["git", "-C", str(uacpi), "rev-parse", "HEAD"], text=True).strip()
    if commit != bootstrap.PIN or subprocess.check_output(
            ["git", "-C", str(uacpi), "status", "--porcelain"], text=True).strip():
        parser.error("uACPI must be the clean pinned submodule")
    output.mkdir(parents=True)
    owner = ROOT / "tests/firmware_devices/src"
    sanitizer_link = []
    if args.cc == "clang":
        runtime = Path(subprocess.check_output(["clang",
            "-print-file-name=libclang_rt.ubsan_standalone-x86_64.so"],
            text=True).strip())
        if not runtime.is_file():
            parser.error("Clang shared UBSan runtime is unavailable")
        sanitizer_link = ["-shared-libsan", "-Wl,-rpath," + str(runtime.parent)]
    sources = [uacpi / "source" / name for name in re.findall(
        r"\b[\w]+\.c\b", (uacpi / "source/files.cmake").read_text())]
    commands = [
        ["iasl", "-p", str(output / "com2"), str(owner / "com2.asl")],
        ["iasl", "-p", str(output / "com2-bad-crs"),
         str(owner / "com2-bad-crs.asl")],
        ["cc" if args.cc == "gcc" else "clang", "-std=c11", "-O1", "-g",
         "-shared", "-fPIC", "-pthread", "-Wall", "-Wextra", "-Werror",
         "-Wl,-z,defs", "-fsanitize=undefined", "-fno-sanitize-recover=all",
         *sanitizer_link,
         "-I" + str(uacpi / "include"), str(ROOT / "tests/firmware_bootstrap/src/host_osl.c"),
         str(owner / "producer.c"), *map(str, sources),
         "-o", str(output / "libdevice.so")],
    ]
    evidence = {"scope": "host-uacpi-device-producer", "uacpi_commit": commit,
                "inputs": {str(p): digest(p) for p in [
                    owner / "com2.asl", owner / "com2-bad-crs.asl",
                    owner / "producer.c",
                    ROOT / "tests/firmware_bootstrap/src/host_osl.c",
                    uacpi / "LICENSE"]}, "commands": []}
    for command in commands:
        run = subprocess.run(command, capture_output=True, text=True,
                             timeout=180)
        evidence["commands"].append({"argv": command, "exit_code": run.returncode,
                                     "stdout": run.stdout, "stderr": run.stderr})
        (output / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n")
        if run.returncode:
            print(run.stdout + run.stderr)
            return 1
    library = ctypes.CDLL(str(output / "libdevice.so"))
    good_status, good_text = run_producer(
        library, (output / "com2.aml").read_bytes())
    bad_status, bad_text = run_producer(
        library, (output / "com2-bad-crs.aml").read_bytes())
    good = json.loads(good_text) if good_status == 0 else None
    expected = {
        "locator": {"kind": "LEGACY_IO", "base": 0x2f8, "length": 8},
        "class": "16550",
        "instance": "COM2",
        "pio": {"base": 0x2f8, "length": 8},
        "irq": {"line": 3, "trigger": 0, "polarity": 0},
    }
    evidence["runs"] = [
        {"mode": "com2", "status": good_status, "record": good},
        {"mode": "bad-crs", "status": bad_status, "record": bad_text},
    ]
    evidence["expected"] = expected
    evidence["passed"] = (good == expected and bad_status == -7 and bad_text == "")
    evidence["artifacts"] = {name: digest(output / name)
                             for name in ("com2.aml", "com2-bad-crs.aml",
                                          "libdevice.so")}
    (output / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n")
    print(json.dumps(evidence["runs"]))
    print("passed=" + str(evidence["passed"]))
    return 0 if evidence["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
