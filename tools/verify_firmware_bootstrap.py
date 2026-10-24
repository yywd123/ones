#!/usr/bin/env python3
"""显式本地uACPI输入的host bootstrap；不进入普通ones构建。"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "services/firmware_service/src"))
from table_directory import build_directory, discover_minimal_closure, TableDirectoryError

PIN = "9c9b26d6291a1cdd9014cc5bb6b03e596697cbfd"
UACPI_STATUS_MAPPING_FAILED = 1
UACPI_STATUS_NOT_FOUND = 6


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sdt(signature, payload, revision=2):
    data = bytearray(36 + len(payload))
    data[:4] = signature
    struct.pack_into("<I", data, 4, len(data))
    data[8] = revision
    data[10:16] = b"ONES  "
    data[16:24] = b"BOOTTEST"
    data[36:] = payload
    data[9] = (-sum(data)) & 255
    return bytes(data)


def fixtures(dsdt):
    fadt = bytearray(sdt(b"FACP", bytes(240), revision=6))
    struct.pack_into("<I", fadt, 40, 0x4000)
    struct.pack_into("<I", fadt, 112, 1 << 20)  # 实验输入本身是hardware reduced，不改写交付后的表。
    struct.pack_into("<Q", fadt, 140, 0x4000)
    fadt[9] = 0
    fadt[9] = (-sum(fadt)) & 255
    rsdp = bytearray(36)
    rsdp[:8] = b"RSD PTR "
    rsdp[9:15] = b"ONES  "
    rsdp[15] = 2
    struct.pack_into("<I", rsdp, 20, 36)
    struct.pack_into("<Q", rsdp, 24, 0x2000)
    rsdp[8] = (-sum(rsdp[:20])) & 255
    rsdp[32] = (-sum(rsdp)) & 255
    return [(0x1000, "RSDP", bytes(rsdp)), (0x2000, "SDT", sdt(b"XSDT", struct.pack("<Q", 0x3000))),
            (0x3000, "SDT", bytes(fadt)), (0x4000, "SDT", dsdt)]


def exercise(library, dsdt, *, mode):
    entries = fixtures(dsdt)
    if mode == "bad-reference":
        root = bytearray(entries[1][2])
        struct.pack_into("<Q", root, 36, 0xdead000)
        root[9] = 0
        root[9] = (-sum(root)) & 255
        entries[1] = (0x2000, "SDT", bytes(root))
    if mode in ("bad-checksum", "checksum-repaired"):
        bad = bytearray(dsdt)
        bad[24] ^= 1
        if mode == "checksum-repaired":
            bad[9] = 0
            bad[9] = (-sum(bad)) & 255
        entries[-1] = (0x4000, "SDT", bytes(bad))
    if mode == "missing-dsdt":
        entries = entries[:-1]
    if mode == "bad-length":
        bad = bytearray(dsdt)
        struct.pack_into("<I", bad, 4, len(bad) + 1)
        bad[9] = 0
        bad[9] = (-sum(bad)) & 255
        entries[-1] = (0x4000, "SDT", bytes(bad))
    directory = build_directory(entries, generation=7)
    before = hashlib.sha256(directory.snapshot).hexdigest()
    backing = {}
    for record in directory.records:
        view = directory.resolve(record.orig_base, record.length, expected_kind=record.kind, generation=7)
        # RSDP只用于bootstrap；普通表的private内容由已验证copy路径产生。
        data = (bytearray(view.data) if record.kind == "RSDP" or mode in ("bad-checksum", "bad-length")
                else directory.copy_table(view))
        backing[record.orig_base] = (ctypes.c_ubyte * len(data)).from_buffer(data)
    requests = []
    callback_type = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.c_uint64, ctypes.c_size_t)
    def resolve(address, length):
        try:
            view = directory.resolve(address, length, generation=7)
            pointer = ctypes.addressof(backing[view.record.orig_base]) + address - view.record.orig_base
            requests.append({"address": address, "length": length, "result": "private-table"})
            return pointer
        except TableDirectoryError as error:
            requests.append({"address": address, "length": length, "result": error.error.value})
            return None
    callback = callback_type(resolve)
    library.ones_host_configure.argtypes = [ctypes.c_uint64, callback_type]
    library.ones_host_configure(0x1000, callback)
    library.ones_host_initialize.restype = ctypes.c_int
    library.uacpi_namespace_load.restype = ctypes.c_int
    library.ones_host_eval.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_uint64)]
    library.ones_host_eval.restype = ctypes.c_int
    library.ones_host_denied_hardware.restype = ctypes.c_uint
    initialization = library.ones_host_initialize()
    namespace = None
    evaluations = []
    if initialization == 0:
        namespace = library.uacpi_namespace_load()
        if namespace == 0:
            for path in (b"\\ANSW", b"\\COPY", b"\\HWRD"):
                value = ctypes.c_uint64()
                status = library.ones_host_eval(path, ctypes.byref(value))
                evaluations.append({"path": path.decode(), "status": status, "value": value.value})
    hardware = library.ones_host_denied_hardware()
    working_dsdt = bytes(backing.get(0x4000, b""))
    after = hashlib.sha256(directory.snapshot).hexdigest()
    unchanged = after == before
    if mode in ("normal", "checksum-repaired"):
        closure = discover_minimal_closure(directory, generation=7)
        ok = (initialization == 0 and namespace == 0 and hardware == 0 and unchanged
              and evaluations[:2] == [{"path": "\\ANSW", "status": 0, "value": 42},
                                      {"path": "\\COPY", "status": 0, "value": 0x12345678}]
              and len(evaluations) == 3 and evaluations[2] == {
                  "path": "\\HWRD", "status": UACPI_STATUS_MAPPING_FAILED, "value": 0}
              and {"address": 0xdead000, "length": 4, "result": "not_found"} in requests
              and struct.unpack_from("<I", working_dsdt, 24)[0] == 0x12345678
              and [v.record.signature for v in closure] == [b"RSDP", b"XSDT", b"FACP", b"DSDT"])
    else:
        expected = {"bad-reference": (UACPI_STATUS_MAPPING_FAILED, None),
                    "bad-checksum": (0, UACPI_STATUS_NOT_FOUND),
                    "missing-dsdt": (0, UACPI_STATUS_NOT_FOUND),
                    "bad-length": (0, UACPI_STATUS_NOT_FOUND)}
        ok = (initialization, namespace) == expected[mode] and unchanged and hardware == 0 and not evaluations
        if mode in ("bad-reference", "missing-dsdt"):
            address = 0xdead000 if mode == "bad-reference" else 0x4000
            ok = ok and {"address": address, "length": 36, "result": "not_found"} in requests
        if mode == "bad-length":
            ok = ok and {"address": 0x4000, "length": len(dsdt) + 1,
                         "result": "out_of_range"} in requests
        if mode == "bad-checksum":
            ok = ok and {"address": 0x4000, "length": len(dsdt),
                         "result": "private-table"} in requests
            ok = ok and all(r["result"] == "private-table" for r in requests)
    library.uacpi_state_reset()
    return {"mode": mode, "initialize_status": initialization, "namespace_status": namespace,
            "evaluations": evaluations, "hardware_denials": hardware, "snapshot_unchanged": unchanged,
            "snapshot_before_sha256": before, "snapshot_after_sha256": after,
            "private_dsdt_before_revision": struct.unpack_from("<I", entries[-1][2], 24)[0]
                if entries[-1][0] == 0x4000 else None,
            "private_dsdt_after_revision": struct.unpack_from("<I", working_dsdt, 24)[0]
                if working_dsdt else None,
            "requests": requests, "passed": ok}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--uacpi", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cc", choices=("gcc", "clang"), default="gcc")
    args = parser.parse_args()
    uacpi, output = args.uacpi.resolve(), args.output.resolve()
    if output.exists():
        parser.error("output must not exist")
    vendored = uacpi / "VENDORED.md"
    if vendored.is_file():
        if PIN not in vendored.read_text():
            parser.error("vendored uACPI does not match the pinned commit")
        commit = PIN
    else:
        commit = subprocess.check_output(["git", "-C", str(uacpi), "rev-parse", "HEAD"], text=True).strip()
        if commit != PIN or subprocess.check_output(["git", "-C", str(uacpi), "status", "--porcelain"], text=True).strip():
            parser.error("uACPI must be the clean pinned local input")
    output.mkdir(parents=True)
    owner = ROOT / "tests/firmware_bootstrap/src"
    sources = [uacpi / "source" / name for name in re.findall(r"\b[\w]+\.c\b", (uacpi / "source/files.cmake").read_text())]
    inputs = [*sources, *sorted((uacpi / "include").rglob("*.h")), uacpi / "source/files.cmake",
              uacpi / "LICENSE", owner / "host_osl.c", owner / "namespace.asl",
              Path(__file__).resolve(), ROOT / "services/firmware_service/src/table_directory.py"]
    if (uacpi / "VENDORED.md").is_file():
        inputs.append(uacpi / "VENDORED.md")
    evidence = {"scope": "host-uacpi-only", "uacpi_commit": commit,
                "inputs": {str(p): digest(p) for p in inputs}, "commands": []}
    sanitizer_link = []
    if args.cc == "clang":
        runtime = Path(subprocess.check_output([args.cc,
            "-print-file-name=libclang_rt.ubsan_standalone-x86_64.so"], text=True).strip())
        if not runtime.is_file():
            parser.error("Clang shared UBSan runtime is unavailable")
        sanitizer_link = ["-shared-libsan", "-Wl,-rpath," + str(runtime.parent)]
        evidence["inputs"][str(runtime)] = digest(runtime)
    commands = [["iasl", "-p", str(output / "namespace"), str(owner / "namespace.asl")],
                [args.cc, "-std=c11", "-O1", "-g", "-shared", "-fPIC", "-pthread",
                 "-Wall", "-Wextra", "-Werror", "-Wl,-z,defs", "-fsanitize=undefined",
                 "-fno-sanitize-recover=all", *sanitizer_link, "-I" + str(uacpi / "include"),
                 str(owner / "host_osl.c"), *map(str, sources), "-o", str(output / "libbootstrap.so")]]
    for command in commands:
        run = subprocess.run(command, capture_output=True, text=True, timeout=120)
        evidence["commands"].append({"argv": command, "exit_code": run.returncode,
                                      "stdout": run.stdout, "stderr": run.stderr})
        (output / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n")
        if run.returncode:
            print(run.stdout + run.stderr)
            return 1
    dsdt = (output / "namespace.aml").read_bytes()
    library = ctypes.CDLL(str(output / "libbootstrap.so"))
    evidence["runs"] = [exercise(library, dsdt, mode=mode)
                        for mode in ("normal", "bad-reference", "bad-checksum", "checksum-repaired",
                                     "missing-dsdt", "bad-length")]
    evidence["artifacts"] = {name: digest(output / name) for name in ("namespace.aml", "libbootstrap.so")}
    evidence["passed"] = all(r["passed"] for r in evidence["runs"])
    (output / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n")
    for result in evidence["runs"]:
        print(json.dumps(result))
    return 0 if evidence["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
