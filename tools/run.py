#!/usr/bin/env python3
"""开一个带窗口的 QEMU，用真实键鼠玩我们自己的画面。

    python3 tools/run.py                 # 全屏终端面板 panel（默认，常驻不退出）
    python3 tools/run.py --program fb-panel    # 旧的显存面板（对照用）
    python3 tools/run.py --program fb-probe    # 一次性探针（跑完断言就退出，画面停住）
    python3 tools/run.py --kernel-rebuild      # 内核/ABI 变了才需要
    python3 tools/run.py --accel tcg           # 想看得更"真"或用 kvm 时手动指定

它做的事只有四步：内核 build-inputs → ones ABI → bundle → 组装 ESP 并起 QEMU。
不做判定：这是交互模式，看到什么就是什么（headless 验收仍走 tools/smoke.py）。
加速默认 auto：有 /dev/kvm 就用 kvm + `-cpu host`，否则回退 tcg + `-cpu max`。

`--program panel` 会顺带编那份第三方终端库（cargo，离线）并加 `--panel-live`，
所以它在窗口里不会自己退出；要 headless 截图仍然用 tools/smoke.py。
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
ZERO = Path(os.environ.get("ZERO_REPO", ROOT.parent / "zero")).resolve()
FIRMWARE = Path(os.environ.get("ZERO_FIRMWARE", "/usr/share/ovmf/OVMF.fd"))
OUT = ROOT / "out" / "run"
MODULE_LIB = (ROOT / "tests" / "module_panel" / "os-terminal" / "target"
              / "x86_64-unknown-none" / "release" / "libos_terminal_abi.a")


def python(script, *args):
    return [sys.executable, str(script), *args]


def kernel_variant(found):
    """返回可用于 ones 的 production 变体名；不可用返回 None。

    production 已改为外部 Root Bundle（LoadFile2），EFI 里不再带 SFS 路径，
    所以按 manifest 的 kernel_closure 变体挑选：
      - `*-external-root`（TRUSTED_UNISOLATED）或 `*-vtd-deny-all` 均可；
      - `-smoke-iN` 是故意注入故障的，`-root-template` 模板 root 不配 ones，
        integration lane 走 TEST.MF/RING3.BIN，也不能配。
    """
    try:
        manifest = json.loads((found / "manifest.json").read_text())
        efi = manifest["kernel_closure"]["artifacts"]["efi"]["path"]
    except (OSError, ValueError, KeyError, TypeError):
        return None
    variant = efi.split("/")[-2]          # output/obj/<mode>/<variant>/zero.efi
    if any(tag in variant for tag in ("-smoke-i", "-qemu-integration", "-root-template")):
        return None
    if "-external-root" in variant or "-vtd-deny-all" in variant:
        return variant
    return None


def kernel_is_usable(found):
    return kernel_variant(found) is not None and (found / "efi").is_file()


def newest_kernel_inputs():
    base = ZERO / "output" / "scaffold-results" / "debug"
    candidates = sorted(base.glob("*/build-inputs")) if base.is_dir() else []
    for found in reversed(candidates):
        if kernel_is_usable(found):
            return found
    return None


def kernel_inputs(rebuild):
    if not rebuild:
        found = newest_kernel_inputs()
        if found and (found / "efi").exists():
            return found
        print("没有可用的内核 build-inputs（要带 external-root 或 vtd-deny-all 的"
              " production lane），先构建（约 3~5 分钟）")
    print("+ scaffold debug production-unisolated-smoke")
    subprocess.run([str(ZERO / "scaffold"), "debug", "production-unisolated-smoke",
                    "--output", "on-failure"], cwd=ZERO)
    found = newest_kernel_inputs()
    if not found:
        sys.exit("内核构建没有产出可用的 build-inputs（没有 external-root/vtd-deny-all 的 production efi）")
    return found


def build_pxe_provider():
    """Zero 的 production 内核只走 LoadFile2；QEMU 里由官方 pxe_provider 替身递 bundle。"""
    sys.path.insert(0, str(ZERO / "tools" / "scaffold"))
    import production_runner
    return production_runner.build_pxe_provider(OUT / "pxe-provider")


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


def module_lib():
    """panel 用的第三方库：优先用现成产物，缺了就在仓库里离线编一遍。"""
    if MODULE_LIB.exists():
        return MODULE_LIB
    print("+ cargo build --release --target x86_64-unknown-none --offline")
    subprocess.run(["cargo", "build", "--release", "--target", "x86_64-unknown-none",
                    "--offline"], cwd=MODULE_LIB.parents[3], check=True)
    if not MODULE_LIB.exists():
        sys.exit("第三方终端库没编出来：" + str(MODULE_LIB))
    return MODULE_LIB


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
    extra = []
    if program == "panel":
        extra = ["--module-lib", str(module_lib()), "--panel-live"]
    subprocess.run(python(ROOT / "tools" / "build.py", "--abi", abi,
                          "--packer", ZERO / "scripts" / "pack-root-bundle.py",
                          "--program", program, "--output", build, *extra), check=True)
    return build


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--program", default="panel",
                        help="ones 的 program 名（默认 panel：全屏终端，常驻；"
                             "fb-panel 是旧的显存面板，fb-probe 是一次性探针）")
    parser.add_argument("--kernel-rebuild", action="store_true")
    parser.add_argument("--no-build", action="store_true", help="复用上次的 bundle")
    parser.add_argument("--accel", choices=("auto", "kvm", "tcg"), default="auto",
                        help="auto=有 /dev/kvm 就用 kvm（快），否则 tcg")
    parser.add_argument("--xhci", action="store_true",
                        help="给 QEMU 加 qemu-xhci + usb-kbd（xhci-probe 用）")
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
    # production 内核不读 SFS：BOOTX64.EFI 是 pxe_provider 替身，经 LoadFile2 递 ROOT.BND。
    shutil.copyfile(build_pxe_provider(), esp / "efi" / "boot" / "bootx64.efi")
    shutil.copyfile(kernel / "efi", esp / "ZERO.EFI")
    shutil.copyfile(build / "root.bnd", esp / "ROOT.BND")

    serial = OUT / "serial.log"
    com2 = OUT / "com2.log"
    for path in (serial, com2):
        if path.exists():
            path.unlink()

    variant = kernel_variant(kernel)
    qemu = [
        "qemu-system-x86_64",
        "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={FIRMWARE}",
        "-drive", f"file=fat:rw:{esp},format=raw",
        "-machine", f"q35,accel={accel}", "-cpu", cpu, "-smp", "1",
        "-vga", "std", "-net", "none", "-m", "512",
    ]
    if variant and "-vtd-deny-all" in variant:
        qemu += ["-device", "intel-iommu,aw-bits=39,intremap=off,caching-mode=off,device-iotlb=off"]
    if args.xhci or args.program == "xhci-probe":
        qemu += ["-device", "qemu-xhci,id=zero-xhci",
                 "-device", "usb-kbd,bus=zero-xhci.0",
                 "-fw_cfg", "name=opt/ovmf/X-PciMmio64Mb,string=0"]
    qemu += [
        "-display", args.display,
        "-chardev", f"file,id=serial0,path={serial}",
        "-serial", "chardev:serial0",
        "-chardev", f"file,id=serial1,path={com2}",
        "-serial", "chardev:serial1",
        "-no-reboot",
    ]
    print("""
加速：%s（-cpu %s）
内核：%s
起 QEMU：鼠标悬停在窗口上就会 grab（PS/2 是相对坐标，不 grab 时指针到窗口边缘
就收不到位移）；Ctrl+Alt+G 可手动切换 grab。
  Ctrl+C 结束。
  串口日志: %s
  COM2 日志: %s
""" % (accel, cpu, kernel, serial, com2))
    print("+", " ".join(qemu))
    try:
        subprocess.run(qemu)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
