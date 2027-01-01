#!/usr/bin/env python3
"""本地桥接：导出首个消费者所需的公开头；不复制runtime或私有include。"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

PROCESS_HEADERS = (
    "zero/abi.h",
    "zero/runtime.h",
    "zero/experimental/capability.h",
    "zero/experimental/capability_syscall.h",
    "zero/experimental/clock.h",
    "zero/experimental/clock_syscall.h",
    "zero/experimental/construction.h",
    "zero/experimental/construction_syscall.h",
    "zero/experimental/endpoint.h",
    "zero/experimental/endpoint_syscall.h",
    "zero/experimental/execution.h",
    "zero/experimental/execution_syscall.h",
    "zero/experimental/memory_object.h",
    "zero/experimental/memory_object_syscall.h",
    "zero/experimental/resource_grant.h",
    "zero/experimental/resource_grant_syscall.h",
    "zero/experimental/wait.h",
    "zero/experimental/wait_syscall.h",
    "zero/experimental/x86_64.h",
    "zero/experimental/x86_64_syscall.h",
)
FIRMWARE_HEADERS = PROCESS_HEADERS + ("zero/experimental/firmware_window.h",)
HEADERS = FIRMWARE_HEADERS
IPC_HEADERS = PROCESS_HEADERS + (
    "zero/experimental/call.h",
    "zero/experimental/call_syscall.h",
    "zero/experimental/memory_slice.h",
    "zero/experimental/memory_slice_syscall.h",
)
DEVICE_HEADERS = PROCESS_HEADERS + (
    "zero/experimental/call.h",
    "zero/experimental/call_syscall.h",
    "zero/experimental/device.h",
    "zero/experimental/device_syscall.h",
    "zero/experimental/device_lease.h",
    "zero/experimental/device_lease_syscall.h",
    "zero/experimental/firmware_window.h",
    "zero/experimental/memory_slice.h",
    "zero/experimental/memory_slice_syscall.h",
    "zero/experimental/pci_window.h",
    "zero/experimental/resource_grant.h",
    "zero/experimental/resource_grant_syscall.h",
    "zero/experimental/x86_64.h",
    "zero/experimental/x86_64_syscall.h",
)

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
    missing = [name for name in headers if not (zero / "include" / name).is_file()]
    if missing:
        # zero 退役公开头时，这份清单必须同步；否则只有跑 run.py 才会撞上裸的 FileNotFoundError。
        raise SystemExit(
            f"ABI snapshot for consumer '{args.consumer}' lists headers zero no longer has: "
            + ", ".join(missing)
            + " (update tools/export_abi.py, or restore the header in zero)")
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
