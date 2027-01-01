#!/usr/bin/env python3
"""显式调用Zero已有Scaffold runner，不建立第二套QEMU生命周期实现。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--zero", required=True, type=Path)
    parser.add_argument("--kernel", required=True, type=Path, help="Scaffold run的build-inputs目录")
    parser.add_argument("--firmware", required=True, type=Path)
    parser.add_argument("--build", type=Path, default=ROOT / "out/build")
    parser.add_argument("--output", type=Path, default=ROOT / "out/smoke")
    parser.add_argument("--screendump", type=Path, default=None,
                        help="root 终止前抓一帧 framebuffer（PPM）")
    parser.add_argument("--send-mouse", default=None,
                        help="相对位移注入，格式 dx,dy（例如 8,0）；需要 kernel 侧 runner 支持")
    parser.add_argument("--xhci", action="store_true",
                        help="给 QEMU 加 qemu-xhci 和 USB HID 设备（xHCI HID probe 用）")
    parser.add_argument("--xhci-device", choices=("keyboard", "mouse"),
                        default="keyboard",
                        help="配合 --xhci 选择 usb-kbd 或 usb-mouse")
    parser.add_argument("--send-keys", default=None,
                        help="按间隔注入 QMP send-key 的 qcode 列表，逗号分隔")
    parser.add_argument("--send-key-interval", type=float, default=1.0)
    parser.add_argument("--send-key-limit", type=int, default=20)
    args = parser.parse_args()
    zero, kernel = args.zero.resolve(), args.kernel.resolve()
    build, output = args.build.resolve(), args.output.resolve()
    if output.exists():
        parser.error("evidence destination must not exist")
    build_manifest = json.loads((build / "manifest.json").read_text())
    if sha(build / "root.bnd") != build_manifest["artifacts"]["root.bnd"]:
        parser.error("ones bundle identity mismatch")
    output.mkdir(parents=True)
    runner = zero / "tools/scaffold/production_runner.py"
    efi = kernel / "efi"
    environment = os.environ.copy()
    # 不继承外部测试注入或完成类别配置。
    for key in list(environment):
        if key.startswith(("ZERO_", "SCAFFOLD_")):
            del environment[key]
    environment.update(ZERO_PRODUCTION_EXPECT="root-terminal-facts",
        ZERO_PRODUCTION_REQUIRE_VTD_DENY_ALL="1", ZERO_QEMU_SMP="1",
        ZERO_QEMU_ACCEL="tcg", ZERO_QEMU_CPU="max", ZERO_QEMU_TIMEOUT="60",
        ZERO_PRODUCTION_ROOT_BUNDLE=str(build / "root.bnd"),
        ZERO_PRODUCTION_ROOT_BUNDLE_SHA256=sha(build / "root.bnd"),
        ZERO_QEMU_PRESERVE_DIR=str(output / "evidence"),
        ZERO_QEMU_RECEIPT_DIR=str(output / "receipt"))
    if args.screendump is not None:
        target = args.screendump if args.screendump.is_absolute() \
            else output / args.screendump
        environment["ZERO_QEMU_SCREENDUMP"] = str(target)
    if args.xhci:
        environment["ZERO_PRODUCTION_XHCI"] = (
            "mouse" if args.xhci_device == "mouse" else "1")
    if args.send_mouse:
        environment["ZERO_QEMU_SEND_MOUSE"] = args.send_mouse
    if args.send_keys:
        environment["ZERO_QEMU_SEND_KEYS"] = args.send_keys
        environment["ZERO_QEMU_SEND_KEY_INTERVAL"] = str(args.send_key_interval)
        environment["ZERO_QEMU_SEND_KEY_LIMIT"] = str(args.send_key_limit)
    command = [sys.executable, str(runner), "--qemu-path", "qemu-system-x86_64",
               str(args.firmware.resolve()), str(efi), sha(efi), "generic"]
    with (output / "run.log").open("w") as log:
        result = subprocess.run(command, cwd=zero, env=environment, stdout=log,
                                stderr=subprocess.STDOUT, timeout=120)
    dump = None
    if result.returncode == 0:
        if not (output / "receipt/receipt-complete").is_file():
            raise RuntimeError("Scaffold runner receipt was not published")
        sys.path.insert(0, str(zero / "tools/scaffold"))
        from dump_decode import decode_dump
        dump = decode_dump((output / "receipt/serial.log").read_bytes())
        (output / "dump.json").write_text(json.dumps(dump, indent=2) + "\n")
    record = {"command": command, "environment": {k: v for k, v in environment.items() if k.startswith("ZERO_")},
              "kernel_input_manifest": json.loads((kernel / "manifest.json").read_text()),
              "efi_sha256": sha(efi), "bundle_sha256": sha(build / "root.bnd"),
              "ones_build": build_manifest, "runner_sha256": sha(runner),
              "firmware_sha256": sha(args.firmware), "runner_exit_status": result.returncode,
              "scope": "GCC Debug / QEMU TCG / q35 + Intel IOMMU / SMP1; startup only"}
    (output / "manifest.json").write_text(json.dumps(record, indent=2) + "\n")
    print((output / "run.log").read_text())
    return result.returncode

if __name__ == "__main__":
    raise SystemExit(main())
