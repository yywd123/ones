#!/usr/bin/env python3
"""本地桥接：导出首个消费者所需的公开头；不复制runtime或私有include。"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

PROCESS_HEADERS = ("zero/experimental/clock.h", "zero/experimental/execution.h",
    "zero/abi.h", "zero/experimental/construction.h", "zero/experimental/memory_object.h",
    "zero/experimental/capability.h", "zero/experimental/wait.h")
FIRMWARE_HEADERS = PROCESS_HEADERS + ("zero/runtime.h", "zero/experimental/debug.h",
    "zero/experimental/firmware_window.h")
HEADERS = FIRMWARE_HEADERS
IPC_HEADERS = PROCESS_HEADERS + ("zero/experimental/endpoint.h",)
DEVICE_HEADERS = PROCESS_HEADERS + ("zero/experimental/device.h",
    "zero/experimental/endpoint.h",
    "zero/experimental/firmware_window.h", "zero/experimental/pci_window.h",
    "zero/experimental/resource_grant.h",
    "zero/runtime.h", "zero/experimental/debug.h")

def digest(data):
    return hashlib.sha256(data).hexdigest()

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--zero", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--consumer", choices=("initial", "process", "ipc", "device", "firmware"), default="initial")
    args = parser.parse_args()
    zero = args.zero.resolve()
    output = args.output.resolve()
    if output.exists():
        parser.error("export destination must not exist; select a new snapshot directory")
    headers = {"initial": HEADERS, "process": PROCESS_HEADERS, "ipc": IPC_HEADERS,
        "device": DEVICE_HEADERS, "firmware": FIRMWARE_HEADERS}[args.consumer]
    payloads = {name: (zero / "include" / name).read_bytes() for name in headers}
    for name, data in payloads.items():
        import re
        for dependency in re.findall(rb"#include\s*<([^>]+)>", data):
            if dependency.decode() not in headers + ("stdint.h", "stddef.h"):
                raise ValueError("unexpected include dependency: " + name)
        target = output / "include" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    record = {
        "purpose": args.consumer + " consumer-specific public ABI snapshot; not a general SDK",
        "zero_root": str(zero),
        "zero_head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=zero, text=True).strip(),
        "zero_status": subprocess.check_output(["git", "status", "--porcelain"], cwd=zero, text=True),
        "headers": {name: digest(data) for name, data in payloads.items()},
    }
    (output / "manifest.json").write_text(json.dumps(record, ensure_ascii=False, indent=2) + "\n")
    print("ABI snapshot:", output)

if __name__ == "__main__":
    main()
