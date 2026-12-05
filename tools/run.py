#!/usr/bin/env python3
"""开一个带窗口的 QEMU，用真实键鼠玩我们自己的画面。

    python3 tools/run.py                 # 交互式显存面板 fb-panel（默认，开着不动也在跑）
    python3 tools/run.py --program fb-probe   # 一次性探针（跑完断言就退出，画面停住）
    python3 tools/run.py --program ps2-probe
    python3 tools/run.py --kernel-rebuild    # 内核/ABI 变了才需要
    python3 tools/run.py --accel tcg         # 想看得更"真"或用 kvm 时手动指定

它做的事只有四步：内核 build-inputs → ones ABI → bundle → 组装 ESP 并起 QEMU。
不做判定：这是交互模式，看到什么就是什么（headless 验收仍走 tools/smoke.py）。
加速默认 auto：有 /dev/kvm 就用 kvm + `-cpu host`，否则回退 tcg + `-cpu max`。
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
ZERO = Path(os.environ.get("ZERO_REPO", ROOT.parent / "zero")).resolve()
FIRMWARE = Path(os.environ.get("ZERO_FIRMWARE", "/usr/share/ovmf/OVMF.fd"))
OUT = ROOT / "out" / "run"


def python(script, *args):
    return [sys.executable, str(script), *args]


def newest_kernel_inputs():
    base = ZERO / "output" / "scaffold-results" / "debug"
    candidates = sorted(base.glob("*/build-inputs")) if base.is_dir() else []
    return candidates[-1] if candidates else None


def kernel_inputs(rebuild):
    if not rebuild:
        found = newest_kernel_inputs()
        if found and (found / "efi").exists():
            return found
        print("没有可用的内核 build-inputs，先构建（约 3~5 分钟）")
    print("+ scaffold debug production-vtd-deny-all-smoke")
    subprocess.run([str(ZERO / "scaffold"), "debug", "production-vtd-deny-all-smoke",
                    "--output", "on-failure"], cwd=ZERO)
    found = newest_kernel_inputs()
    if not found:
        sys.exit("内核构建没有产出 build-inputs")
    return found


def choose_accel(request):
    """返回 (accel, cpu)。auto 只在 /dev/kvm 真的可读写时才选 kvm。

    kvm 下必须用 `-cpu host`（`-cpu max` 是 TCG 的模型）；tcg 下反过来不能用 host。
    两者不能靠 `accel=kvm:tcg` 串起来 —— 回退到 tcg 时 cpu 型号会一起错。
    """
    kvm_usable = os.path.exists("/dev/kvm") and os.access("/dev/kvm", os.R_OK | os.W_OK)
    if request == "kvm" and not kvm_usable:
        sys.exit("/dev/kvm 不可读写：用 --accel tcg，或先把用户加进 kvm 组")
    if request == "kvm" or (request == "auto" and kvm_usable):
        return "kvm", "host"
    return "tcg", "max"


def build_bundle(program):
    abi = OUT / "abi"
    if abi.exists():
        shutil.rmtree(abi)
    subprocess.run(python(ROOT / "tools" / "export_abi.py", "--zero", ZERO,
                          "--consumer", "device", "--output", abi),
                   check=True, stdout=subprocess.DEVNULL)
    build = OUT / f"build-{program}"
    if build.exists():
        shutil.rmtree(build)
    subprocess.run(python(ROOT / "tools" / "build.py", "--abi", abi,
                          "--packer", ZERO / "scripts" / "pack-root-bundle.py",
                          "--program", program, "--output", build), check=True)
    return build


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--program", default="fb-panel",
                        help="ones 的 program 名（默认 fb-panel：一直运行、10Hz 重画；"
                             "fb-probe 是一次性探针）")
    parser.add_argument("--kernel-rebuild", action="store_true")
    parser.add_argument("--no-build", action="store_true", help="复用上次的 bundle")
    parser.add_argument("--accel", choices=("auto", "kvm", "tcg"), default="auto",
                        help="auto=有 /dev/kvm 就用 kvm（快），否则 tcg")
    parser.add_argument("--display", default="gtk,grab-on-hover=on",
                        help="QEMU display backend（默认 gtk 且悬停即抓指针；"
                             "PS/2 是相对坐标，不抓指针一碰窗口边缘就不动了）")
    args = parser.parse_args()

    accel, cpu = choose_accel(args.accel)
    OUT.mkdir(parents=True, exist_ok=True)
    kernel = kernel_inputs(args.kernel_rebuild)
    build = OUT / f"build-{args.program}"
    if not args.no_build or not (build / "root.bnd").exists():
        build = build_bundle(args.program)

    esp = OUT / "esp"
    if esp.exists():
        shutil.rmtree(esp)
    (esp / "efi" / "boot").mkdir(parents=True)
    (esp / "efi" / "zero").mkdir(parents=True)
    shutil.copyfile(kernel / "efi", esp / "efi" / "boot" / "bootx64.efi")
    shutil.copyfile(build / "root.bnd", esp / "efi" / "zero" / "root.bnd")

    serial = OUT / "serial.log"
    com2 = OUT / "com2.log"
    for path in (serial, com2):
        if path.exists():
            path.unlink()

    qemu = [
        "qemu-system-x86_64",
        "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={FIRMWARE}",
        "-drive", f"file=fat:rw:{esp},format=raw",
        "-machine", f"q35,accel={accel}", "-cpu", cpu, "-smp", "1",
        "-vga", "std", "-net", "none", "-m", "512",
        "-device", "intel-iommu,aw-bits=39,intremap=off,caching-mode=off,device-iotlb=off",
        "-display", args.display,
        "-chardev", f"file,id=serial0,path={serial}",
        "-serial", "chardev:serial0",
        "-chardev", f"file,id=serial1,path={com2}",
        "-serial", "chardev:serial1",
        "-no-reboot",
    ]
    print("""
加速：%s（-cpu %s）
起 QEMU：鼠标悬停在窗口上就会 grab（PS/2 是相对坐标，不 grab 时指针到窗口边缘
就收不到位移）；Ctrl+Alt+G 可手动切换 grab。
  Ctrl+C 结束。
  串口日志: %s
  COM2 日志: %s
""" % (accel, cpu, serial, com2))
    print("+", " ".join(qemu))
    try:
        subprocess.run(qemu)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
