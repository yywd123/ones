#!/usr/bin/env python3
"""跑我们自己的演示：内核 build-inputs、ones ABI、bundle、guest 一次到位。

    python3 tools/lab.py                 # 列出实验
    python3 tools/lab.py fb              # 显存面板（默认注入鼠标 + 截图）
    python3 tools/lab.py ps2             # PS/2 键盘：press + release
    python3 tools/lab.py keys            # 只打键（红证人：指针侧无位移）
    python3 tools/lab.py mouse           # 只鼠标（红证人：键盘侧零投递）
    python3 tools/lab.py com2            # COM2 grant：真实中断 + 撤销唤醒

    python3 tools/lab.py fb --mouse 16,-8 --no-shot
    python3 tools/lab.py fb --kernel-rebuild   # 内核/ABI 变了才需要

只做编排，不复制 runner 与 smoke 的任何判定逻辑：最终结论仍由
production_runner 的 exit_reason 与我们解码出的 main_status 决定。
"""
import argparse
import binascii
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
ZERO = Path(os.environ.get("ZERO_REPO", ROOT.parent / "zero")).resolve()
FIRMWARE = Path(os.environ.get("ZERO_FIRMWARE", "/usr/share/ovmf/OVMF.fd"))
LAB = ROOT / "out" / "lab"
ABI = LAB / "abi"
RUNS = LAB / "runs"

PRESETS = {
    "fb": {
        "program": "fb-probe",
        "about": "显存面板：鼠标十字 + 拖尾 + 计数（MMIO grant）",
        "mouse": "8,0",
        "shot": True,
    },
    "ps2": {
        "program": "ps2-probe",
        "about": "PS/2 全链路：键盘 press+release 与鼠标移动都要到",
        "keys": "a",
        "mouse": "8,0",
        "shot": False,
    },
    "keys": {
        "program": "ps2-probe",
        "about": "只打键（红证人：键盘有 press+release，指针侧报无位移）",
        "keys": "a",
        "shot": False,
    },
    "mouse": {
        "program": "ps2-probe",
        "about": "PS/2 鼠标：真实位移事件（IRQ12 leaf）",
        "mouse": "8,0",
        "shot": False,
    },
    "com2": {
        "program": "device-claim",
        "about": "COM2 grant：UART 中断唤醒 + 撤根唤醒等待者",
        "shot": False,
    },
}


def python(script, *args):
    return [sys.executable, str(script), *args]


def run(cmd, **kwargs):
    print("+", " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], **kwargs)


def newest_kernel_inputs():
    base = ZERO / "output" / "scaffold-results" / "debug"
    if not base.is_dir():
        return None
    candidates = sorted(base.glob("*/build-inputs"))
    return candidates[-1] if candidates else None


def kernel_inputs(rebuild):
    if not rebuild:
        found = newest_kernel_inputs()
        if found:
            return found
        print("没有 build-inputs，先构建内核")
    result = run([ZERO / "scaffold", "debug", "production-vtd-deny-all-smoke",
                  "--output", "on-failure"], cwd=ZERO)
    # 该 profile 在 run 阶段预期报错（root 终止即结束），只看是否产出 build-inputs。
    found = newest_kernel_inputs()
    if not found:
        sys.exit(f"内核构建没有产出 build-inputs（scaffold 退出码 {result.returncode}）")
    return found


def build_bundle(program):
    if ABI.exists():
        shutil.rmtree(ABI)
    if run(python(ROOT / "tools" / "export_abi.py", "--zero", ZERO,
                  "--consumer", "device", "--output", ABI),
           stdout=subprocess.DEVNULL).returncode != 0:
        sys.exit("ABI 导出失败")
    out = LAB / f"build-{program}"
    if out.exists():
        shutil.rmtree(out)
    result = run(python(ROOT / "tools" / "build.py", "--abi", ABI,
                        "--packer", ZERO / "scripts" / "pack-root-bundle.py",
                        "--program", program, "--output", out))
    if result.returncode != 0:
        sys.exit("bundle 构建失败")
    return out


def decode_status(serial):
    data = serial.read_bytes()
    try:
        text = binascii.unhexlify(data.replace(b"\r", b"").replace(b"\n", b"")).decode(
            "utf-8", "replace")
    except (binascii.Error, ValueError):
        text = data.decode("utf-8", "replace")
    for line in text.splitlines():
        if "main_status" in line:
            return line.strip()
    return None


def convert_shot(run_dir):
    """runner 的 screendump 写的是 PPM（文件名由我们给），这里转成真 PNG 方便直接看。"""
    ppm = run_dir / "frame.png"
    if not ppm.exists():
        return None
    head = ppm.read_bytes()[:8]
    if not head.startswith(b"P6"):
        return ppm
    try:
        from PIL import Image
    except ImportError:
        note = run_dir / "frame-is-ppm.txt"
        note.write_text("没有 PIL，frame.png 其实是 PPM；用 `pnmtojpeg` 或浏览器之外的工具转一下。\n")
        return ppm
    png = run_dir / "frame-view.png"
    Image.open(ppm).save(png)
    return png


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("experiment", nargs="?", choices=sorted(PRESETS))
    parser.add_argument("--mouse", help="相对位移 dx,dy（覆盖预设；用 none 关掉）")
    parser.add_argument("--keys", help="QMP qcode 列表，逗号分隔（用 none 关掉）")
    parser.add_argument("--interval", type=float, default=1.0, help="注入间隔，单位秒")
    parser.add_argument("--limit", type=int, default=20, help="注入次数上限")
    parser.add_argument("--shot", dest="shot", action="store_true", help="强制截图")
    parser.add_argument("--no-shot", dest="shot", action="store_false", help="不截图")
    parser.add_argument("--kernel-rebuild", action="store_true", help="重新构建内核 build-inputs")
    parser.add_argument("--firmware", type=Path, default=FIRMWARE)
    parser.set_defaults(shot=None)
    args = parser.parse_args()

    if not args.experiment:
        print("可用实验：\n")
        for name, spec in sorted(PRESETS.items()):
            print(f"  {name:6s} {spec['about']}\n         程序 {spec['program']}")
        print("\n例：python3 tools/lab.py fb --mouse 16,-8")
        return

    preset = PRESETS[args.experiment]
    mouse = preset.get("mouse") if args.mouse is None else args.mouse
    keys = preset.get("keys") if args.keys is None else args.keys
    shot = preset.get("shot", False) if args.shot is None else args.shot
    mouse = None if mouse in (None, "none") else mouse
    keys = None if keys in (None, "none") else keys

    kernel = kernel_inputs(args.kernel_rebuild)
    print(f"内核 build-inputs: {kernel}")
    build = build_bundle(preset["program"])

    run_dir = RUNS / f"{args.experiment}-{time.strftime('%Y%m%dT%H%M%S')}"
    RUNS.mkdir(parents=True, exist_ok=True)
    cmd = python(ROOT / "tools" / "smoke.py", "--zero", ZERO, "--kernel", kernel,
                 "--firmware", args.firmware, "--build", build, "--output", run_dir)
    if mouse:
        cmd += ["--send-mouse", mouse]
    if keys:
        cmd += ["--send-keys", keys, "--send-key-interval", str(args.interval),
                "--send-key-limit", str(args.limit)]
    if shot:
        cmd += ["--screendump", "frame.png"]
    result = run(cmd)

    print("\n==== 结果 ====")
    print(f"证据目录: {run_dir}")
    terminal = run_dir / "receipt" / "runner-terminal.txt"
    if terminal.exists():
        for line in terminal.read_text(errors="replace").splitlines():
            if line.startswith(("exit_reason", "qemu_status")):
                print(line.strip())
    status = decode_status(run_dir / "receipt" / "serial.log")
    if status:
        print("guest:", status)
    png = convert_shot(run_dir)
    if png:
        print(f"截图: {png}")
    print(f"smoke 退出码: {result.returncode}")


if __name__ == "__main__":
    main()
