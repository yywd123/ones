#!/usr/bin/env python3
"""只用显式ABI快照构建；bundle producer暂由显式外部工具提供。"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
UACPI_ROOT = ROOT / "third_party/uacpi"
UACPI_SOURCES = tuple(UACPI_ROOT / "source" / name for name in (
    "tables.c", "types.c", "uacpi.c", "utilities.c", "interpreter.c",
    "opcodes.c", "namespace.c", "stdlib.c", "shareable.c", "opregion.c",
    "default_handlers.c", "io.c", "notify.c", "sleep.c", "registers.c",
    "resources.c", "event.c", "mutex.c", "osi.c"))

def crc32_bytes(data):
    """和 ABI 里的 crc32_update 同一套（初值 0、无末尾取反）。"""
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ 0xEDB88320 if crc & 1 else crc >> 1
    return crc


def bundle_tail(output, names):
    """成员 ELF 的目录 + 字节 + trailer。

    布局是 ones 自己的（内核只把 bundle 原样映射进来）：尾部紧贴 bundle 末尾，
    trailer 记尾巴自己的长度，所以生产者不需要知道 bundle 前面有多长。
    """
    import struct
    blobs = [(name, (output / (name + ".elf")).read_bytes()) for name in names]
    offset = 16 + 32 * len(blobs)
    entries, body = bytearray(), bytearray()
    for name, data in blobs:
        entries += name.encode().ljust(16, b"\0")[:16] + struct.pack("<QQ", offset, len(data))
        pad = (-len(data)) % 8
        body += data + b"\0" * pad
        offset += len(data) + pad
    tail = bytearray(b"ZONETAL0" + struct.pack("<HHI", 1, len(blobs), 0))
    tail += entries + body
    tail += b"ZONETAIL" + struct.pack("<QII", len(tail), len(blobs),
                                      crc32_bytes(tail)) + b"\0" * 8
    return bytes(tail)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--abi", required=True, type=Path)
    parser.add_argument("--packer", required=True, type=Path)
    parser.add_argument("--output", type=Path, default=ROOT / "out/build")
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--panel-live", action="store_true",
                        help="panel 常驻不自动退出（手动看效果时用）")
    parser.add_argument("--igfx-modeset-replay", action="store_true",
                        help="igfx-probe: firmware 同模式 replay 测试（先关 plane，重写 timing/trans/DDI）")
    parser.add_argument("--igfx-modeset-change", action="store_true",
                        help="igfx-probe: replay 后切换模式测试 PLL/timing/plane 更新")
    parser.add_argument("--igfx-modeset-change-1024", action="store_true",
                        help="igfx-probe: 模式切换目标改为 1024x768@60（默认 1280x720）")
    parser.add_argument("--igfx-modeset-sequence", action="store_true",
                        help="igfx-probe: 跳过 flip/GTT/replay，按 720p→1024x768→1080p 连续切模式，每步等串口")
    parser.add_argument("--igfx-modeset-edid", action="store_true",
                        help="igfx-probe: 读 GMBUS EDID、解析 DTD，用 EDID 的 1280x720 timing 切模式并等串口")
    parser.add_argument("--igfx-modeset-edid-interactive", action="store_true",
                        help="igfx-probe: 读 EDID 后进入交互模式，串口 Up/Down 切换分辨率，q 退出")
    parser.add_argument("--igfx-flip-events", action="store_true",
                        help="igfx-probe: 自有 surface/GTT 分配 + 轮询式 vblank/flip 完成事件测试")
    parser.add_argument("--igfx-serial-next", action="store_true",
                        help="igfx-probe: 每步结果打到串口后等待一个字节再继续下一项")
    parser.add_argument("--igfx-gpgpu", action="store_true",
                        help="igfx-probe: 追加最小 Gen9 GPGPU dispatch（skeleton add1，1 组+4 组）")
    parser.add_argument("--program", choices=("initial", "child-wait", "ipc-probe", "uacpi", "firmware-probe", "ps2-probe", "fb-probe", "fb-panel", "module-probe", "panel", "igfx-probe", "xhci-probe", "xhci-monitor"), default="initial")
    parser.add_argument("--module-lib", type=Path,
                        help="module-probe 的第三方静态库（已按 RX/R/RW 三段链接进去）")
    parser.add_argument("--bad-expectation", action="store_true")
    parser.add_argument("--expect-no-mouse", action="store_true",
                        help="fb-probe 红证人：不注入鼠标时必须一次都不画")
    parser.add_argument("--bad-rights", action="store_true")
    parser.add_argument("--peer-death", action="store_true")
    parser.add_argument("--bad-peer-death", action="store_true")
    parser.add_argument("--peer-waiter", action="store_true")
    parser.add_argument("--waiter-probe", action="store_true",
                        help="ipc-probe：先观察到 receive_waiter_count==1 再唤醒")
    parser.add_argument("--bad-waiter-probe", action="store_true")
    parser.add_argument("--bad-registration-probe", action="store_true")
    parser.add_argument("--bad-peer-waiter", action="store_true")

    args = parser.parse_args()
    if args.bad_rights and args.program != "ipc-probe":
        parser.error("--bad-rights requires ipc-probe")
    if args.expect_no_mouse and args.program != "fb-probe":
        parser.error("--expect-no-mouse requires fb-probe")
    if args.peer_death and args.program != "ipc-probe":
        parser.error("--peer-death requires ipc-probe")
    if args.bad_peer_death and not args.peer_death:
        parser.error("--bad-peer-death requires --peer-death")
    if args.waiter_probe and args.program != "ipc-probe":
        parser.error("--waiter-probe requires ipc-probe")
    if args.bad_waiter_probe and not args.waiter_probe:
        parser.error("--bad-waiter-probe requires --waiter-probe")
    if args.bad_registration_probe and not args.waiter_probe:
        parser.error("--bad-registration-probe requires --waiter-probe")
    if args.peer_waiter and args.program != "ipc-probe":
        parser.error("--peer-waiter requires ipc-probe")
    if args.bad_peer_waiter and not args.peer_waiter:
        parser.error("--bad-peer-waiter requires --peer-waiter")
    abi, packer, output = args.abi.resolve(), args.packer.resolve(), args.output.resolve()
    manifest = json.loads((abi / "manifest.json").read_text())
    for name, expected in manifest["headers"].items():
        if sha(abi / "include" / name) != expected:
            parser.error("ABI snapshot identity mismatch: " + name)
    output.mkdir(parents=True, exist_ok=True)
    flags = ["-std=gnu2x", "-O2", "-Wall", "-Wextra", "-Werror", "-ffreestanding",
             "-nostdlib", "-fno-pie", "-fno-pic", "-fno-stack-protector",
             "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-m64",
             "-I" + str(abi / "include"), "-MMD"]
    if args.bad_expectation:
        flags += ["-DONES_BAD_EXPECTATION=1"]
    if args.expect_no_mouse:
        flags += ["-DONES_FB_EXPECT_NO_MOUSE=1"]
    sources = [ROOT / "runtime/src/x86_64/start.S",
        ROOT / "runtime/src/syscall.c", ROOT / "init/src/main.c"]
    if args.program in ("uacpi", "firmware-probe", "ps2-probe"):
        sources.append(ROOT / "runtime/src/uacpi_osl.c")
        if args.program in ("firmware-probe", "ps2-probe"):
            sources.append(ROOT / "runtime/src/firmware_discovery.c")
        if args.program == "ps2-probe":
            sources.append(ROOT / "runtime/src/ps2_discovery.c")
        sources.extend(UACPI_SOURCES)
        flags += ["-I" + str(UACPI_ROOT / "include"),
                  "-I" + str(ROOT / "runtime/src"),
                  "-Os", "-ffunction-sections", "-fdata-sections",
                  "-DONES_UACPI=1"]
    child_sources = []
    child_extra = []
    extra_children = []
    extra_objects = []
    # 本程序显式声明的仓内私有头（不是 ABI 输入，也不是任意 tests/ 头）：
    # probe 的 boot 布局需要 main 与 guest 共用一份定义。
    declared_private = []
    if args.program == "firmware-probe":
        sources[2] = ROOT / "tests/firmware_probe/src/main.c"
    elif args.program == "ps2-probe":
        sources[2] = ROOT / "tests/ps2_probe/src/main.c"
        # child 直接复用生产控制器状态机与 PIO capability 适配层。
        flags += ["-I" + str(ROOT / "drivers/ps2/src"), "-I" + str(ROOT / "drivers/input/src"), "-I" + str(ROOT / "runtime/src")]
        declared_private = [ROOT / "tests/ps2_probe/src/probe_boot.h"]
        child_sources = [ROOT / "tests/ps2_probe/src/child.c",
            ROOT / "tests/process_probe/src/child.ld",
            ROOT / "tests/process_probe/src/start.S"]
        child_extra = [ROOT / "drivers/ps2/src/ps2_capability.c",
            ROOT / "drivers/ps2/src/controller.c",
            ROOT / "drivers/ps2/src/decode.c",
            ROOT / "drivers/ps2/src/keyboard.c",
            ROOT / "drivers/ps2/src/keymap_set2_to_hid.c",
            ROOT / "drivers/ps2/src/pointer.c",
            ROOT / "drivers/ps2/src/driver.c",
            ROOT / "runtime/src/syscall.c"]
        # 第二个 guest 进程：只持有 endpoint receive cap，证明事件跨进程。
        extra_children = [{
            "name": "client",
            "sources": [ROOT / "tests/ps2_probe/src/client.c",
                ROOT / "tests/process_probe/src/child.ld",
                ROOT / "tests/process_probe/src/start.S"],
            "extra": [ROOT / "runtime/src/syscall.c"],
        }]
    elif args.program == "module-probe":
        # 成员的形状由 module.ld 决定：RX 段 + RW 段，没有 W+X。
        if not args.module_lib or not args.module_lib.is_file():
            parser.error("--module-lib 需要一份真实的静态库")
        sources[2] = ROOT / "tests/module_probe/src/main.c"
        flags += ["-I" + str(ROOT / "runtime/src")]
        extra_children = [{
            "name": "module",
            "sources": [ROOT / "tests/module_probe/src/stub.c",
                ROOT / "tests/module_probe/src/module.ld",
                ROOT / "tests/module_probe/src/start.S"],
            "extra": [ROOT / "runtime/src/syscall.c",
                ROOT / "runtime/src/alloc.c", args.module_lib.resolve()],
        }]
    elif args.program == "panel":
        # 面板：root 拿固件窗口/MMIO 映射显存 + PS/2 PIO，模块在 ring 3 里跑真终端库。
        # 拖尾/指针画面已去掉，root 只做"转发字节 + 贴屏"。
        if not args.module_lib or not args.module_lib.is_file():
            parser.error("--module-lib 需要一份真实的静态库")
        sources[2] = ROOT / "tests/module_panel/src/main.c"
        if args.panel_live:
            flags += ["-DONES_PANEL_LIVE=1"]
        sources += [ROOT / "drivers/ps2/src/ps2_capability.c",
            ROOT / "drivers/ps2/src/controller.c",
            ROOT / "runtime/src/serial.c"]
        flags += ["-I" + str(ROOT / "runtime/src"),
                  "-I" + str(ROOT / "drivers/ps2/src"),
                  "-I" + str(ROOT / "drivers/input/src")]
        extra_children = [{
            "name": "module",
            "sources": [ROOT / "tests/module_panel/src/stub.c",
                ROOT / "tests/module_panel/src/module.ld",
                ROOT / "tests/module_panel/src/start.S"],
            "extra": [ROOT / "runtime/src/syscall.c",
                ROOT / "runtime/src/alloc.c", args.module_lib.resolve()],
        }]
    elif args.program == "igfx-probe":
        # 原生 Intel iGPU probe：PCI/OpRegion/VBT，接管 firmware plane A 做 BAR2/GTT/flip 验证。
        sources[2] = ROOT / "tests/igfx_probe/src/main.c"
        sources += [ROOT / "drivers/igfx/src/gen9/igfx_gen9_pci.c",
            ROOT / "drivers/igfx/src/igfx_mmio.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_opregion.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_vbt.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_display.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_modeset.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_edid.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_surface.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_gtt.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_rcs.c",
            ROOT / "drivers/igfx/src/gen9/igfx_gen9_gpgpu.c"]
        flags += ["-I" + str(ROOT / "drivers/igfx/src"),
                  "-I" + str(ROOT / "drivers/igfx/src/gen9"),
                  "-I" + str(ROOT / "runtime/src")]
        if args.igfx_modeset_replay:
            flags += ["-DIGFX_PROBE_MODESET_REPLAY=1"]
        if args.igfx_modeset_change:
            flags += ["-DIGFX_PROBE_MODESET_CHANGE=1"]
        if args.igfx_modeset_change_1024:
            flags += ["-DIGFX_PROBE_MODESET_CHANGE_1024=1"]
        if args.igfx_modeset_sequence:
            flags += ["-DIGFX_PROBE_MODESET_SEQUENCE=1"]
        if args.igfx_modeset_edid:
            flags += ["-DIGFX_PROBE_MODESET_EDID=1"]
        if args.igfx_modeset_edid_interactive:
            flags += ["-DIGFX_PROBE_MODESET_EDID=1",
                      "-DIGFX_PROBE_MODESET_EDID_INTERACTIVE=1",
                      "-DIGFX_PROBE_SERIAL_NEXT=1"]
        if args.igfx_flip_events:
            flags += ["-DIGFX_PROBE_FLIP_EVENTS=1"]
        if args.igfx_serial_next:
            flags += ["-DIGFX_PROBE_SERIAL_NEXT=1"]
        if args.igfx_gpgpu:
            flags += ["-DIGFX_PROBE_GPGPU=1"]
            declared_private = [ROOT / "tests/igfx_probe/src/igfx_add1_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_saxpy2_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_saxpy2_v4_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_saxpy2_v4x8_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_saxpy2_gs8_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_saxpy2_mt_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_slm_test_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_sgemm_naive2_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_sgemm_tile4x4_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_sgemm_slm_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_int8_dot_w_kernel.h",
                               ROOT / "tests/igfx_probe/src/igfx_int8_dot_u4_kernel.h"]
    elif args.program == "fb-panel":
        # 交互式显存面板：同一条 PCI/DISPI/MMIO/PS-2 链路，但没有 guest 子进程
        # （不写统计页、不做断言），主循环永不退出。键盘解析复用生产解码器。
        sources[2] = ROOT / "tests/fb_panel/src/main.c"
        sources += [ROOT / "drivers/ps2/src/ps2_capability.c",
            ROOT / "drivers/ps2/src/controller.c",
            ROOT / "drivers/ps2/src/decode.c",
            ROOT / "drivers/ps2/src/keyboard.c",
            ROOT / "drivers/ps2/src/keymap_set2_to_hid.c",
            ROOT / "drivers/ps2/src/keymap.c",
            ROOT / "drivers/ps2/src/pointer.c"]
        flags += ["-I" + str(ROOT / "drivers/ps2/src"), "-I" + str(ROOT / "drivers/input/src")]
        # 点阵表是生成物（tools/gen_font.py 写到 fb_probe/src），不属于 ABI，
        # 也不在运行时/驱动树里：显式作为私有头声明，别放宽 include 审计。
        flags += ["-I" + str(ROOT / "tests/fb_probe/src")]
        declared_private = [ROOT / "tests/fb_probe/src/font8x16.h"]
    elif args.program in ("xhci-probe", "xhci-monitor"):
        # QEMU/真机 xHCI + usb-kbd/usb-mouse 的真实消费方：驱动核心复用 drivers/usb/xhci。
        sources[2] = ROOT / "tests/xhci_probe/src/main.c"
        sources += [ROOT / "drivers/usb/xhci/src/xhci_controller.c",
            ROOT / "drivers/usb/xhci/src/xhci_desc.c",
            ROOT / "drivers/usb/xhci/src/xhci_enum.c",
            ROOT / "drivers/usb/hid/src/boot_keyboard.c"]
        flags += ["-I" + str(ROOT / "drivers/usb/xhci/src"),
                  "-I" + str(ROOT / "drivers/usb/hid/src"),
                  "-I" + str(ROOT / "drivers/input/src"),
                  "-I" + str(ROOT / "tests/xhci_probe/src"),
                  "-I" + str(ROOT / "runtime/src")]
        declared_private = [ROOT / "tests/xhci_probe/src/hid_probe_boot.h"]
        if args.program == "xhci-monitor":
            flags += ["-DONES_XHCI_MONITOR=1"]
        extra_children = [] if args.program == "xhci-monitor" else [{
            "name": "client",
            "sources": [ROOT / "tests/xhci_probe/src/client.c",
                ROOT / "tests/process_probe/src/child.ld",
                ROOT / "tests/process_probe/src/start.S"],
            "extra": [ROOT / "runtime/src/syscall.c",
                ROOT / "drivers/usb/hid/src/boot_keyboard.c"],
        }, {
            "name": "broker",
            "sources": [ROOT / "tests/xhci_probe/src/broker.c",
                ROOT / "tests/process_probe/src/child.ld",
                ROOT / "tests/process_probe/src/start.S"],
            "extra": [ROOT / "runtime/src/syscall.c",
                ROOT / "drivers/input/src/input_broker.c"],
        }]
    elif args.program == "fb-probe":
        # 没有 guest 驱动子进程：PCI 事实、grant、显存绘制与指针中断都在 root 里。
        sources[2] = ROOT / "tests/fb_probe/src/main.c"
        # 直接复用生产 PS/2 控制器与指针包解析器（不是在 probe 里复写一份）。
        sources += [ROOT / "drivers/ps2/src/ps2_capability.c",
            ROOT / "drivers/ps2/src/controller.c",
            ROOT / "drivers/ps2/src/pointer.c"]
        flags += ["-I" + str(ROOT / "drivers/ps2/src"), "-I" + str(ROOT / "drivers/input/src")]
        declared_private = [ROOT / "tests/fb_probe/src/fb_probe_boot.h"]
        # 唯一一个 guest：只读统计页，核对 root 写回的数字。
        child_sources = [ROOT / "tests/fb_probe/src/child.c",
            ROOT / "tests/process_probe/src/child.ld",
            ROOT / "tests/process_probe/src/start.S"]
        child_extra = [ROOT / "runtime/src/syscall.c"]
    elif args.program not in ("initial", "uacpi"):
        sources[2] = ROOT / "tests/process_probe/src/parent.c"
        child_sources = [ROOT / "tests/process_probe/src/child.c", ROOT / "tests/process_probe/src/child.ld",
            ROOT / "tests/process_probe/src/start.S"]
        child_extra = [ROOT / "runtime/src/syscall.c"]
        if args.program == "ipc-probe":
            flags += ["-DONES_IPC_PROBE=1"]
            if args.peer_waiter:
                flags += ["-DONES_PEER_DEATH_WAITER=1"]
            if args.waiter_probe:
                flags += ["-DONES_WAITER_PROBE=1"]
                if args.bad_waiter_probe:
                    flags += ["-DONES_BAD_WAITER_PROBE=1"]
                if args.bad_registration_probe:
                    flags += ["-DONES_BAD_REGISTRATION_PROBE=1"]

    # 用 COM2 打日志的程序：serial.c 是它们的公共实现，没被别的分支加过就补上。
    serial_source = ROOT / "runtime/src/serial.c"
    if args.program in ("firmware-probe", "ps2-probe", "module-probe", "fb-probe",
                        "panel", "igfx-probe", "xhci-probe", "xhci-monitor") and serial_source not in sources:
        sources.append(serial_source)

    children = []
    if child_sources:
        children.append({"name": "child", "sources": child_sources,
                         "extra": child_extra})
    children += extra_children

    if children:
        # child 映像只有一个代码页（4096 B）的预算：按大小编译，并让链接器收掉
        # 没被引用的函数（-ffunction-sections 已经开了，缺的是 --gc-sections）。
        child_flags = flags + ["-Oz"]
        with (output / "child-build.log").open("w") as log:
            for child in children:
                name, sources_c, extra = child["name"], child["sources"], child["extra"]
                archives = [Path(source) for source in extra
                            if Path(source).suffix in (".a", ".rlib")]
                extra = [source for source in extra if source not in archives]
                extra_objects_c = [output / (name + "-" + Path(source).stem + ".o")
                                   for source in extra]
                commands = [
                    [args.cc, *child_flags, "-c", str(sources_c[0]), "-o",
                     str(output / (name + ".o"))],
                    [args.cc, *child_flags, "-c", str(sources_c[2]), "-o",
                     str(output / (name + "-start.o"))]]
                commands += [[args.cc, *child_flags, "-c", str(source), "-o", str(object)]
                             for source, object in zip(extra, extra_objects_c)]
                commands += [
                    ["ld", "-nostdlib", "-z", "noexecstack", "--gc-sections",
                     "-T", str(sources_c[1]),
                     "-o", str(output / (name + ".elf")),
                     str(output / (name + "-start.o")), str(output / (name + ".o")),
                     *map(str, extra_objects_c), *map(str, archives)]]
                for command in commands:
                    subprocess.run(command, check=True, stdout=log,
                                   stderr=subprocess.STDOUT, timeout=60)
                child["objects"] = [output / (name + ".o"), output / (name + "-start.o")]
                child["extra_objects"] = extra_objects_c
        flags += ["-I" + str(output)]
        if args.bad_rights:
            flags += ["-DONES_BAD_RIGHTS=1"]
        if args.peer_death:
            flags += ["-DONES_PEER_DEATH=1"]
        if args.peer_waiter:
            flags += ["-DONES_PEER_DEATH=1", "-DONES_PEER_DEATH_WAITER=1"]
        if args.bad_peer_waiter:
            flags += ["-DONES_BAD_PEER_WAITER=1"]
        if args.bad_peer_death:
            flags += ["-DONES_BAD_PEER_DEATH=1"]

    if child_sources or extra_children:
        sources += [ROOT / "runtime/src/elf_loader.c",
                    ROOT / "runtime/src/bundle_member.c"]
        if "-I" + str(ROOT / "runtime/src") not in flags:
            flags += ["-I" + str(ROOT / "runtime/src")]

    objects = [output / (Path(source).stem + ".o") for source in sources]
    commands = [[args.cc, *flags, "-c", str(source), "-o", str(obj)]
                for source, obj in zip(sources, objects)]
    linker = ROOT / "init/src/x86_64/init.ld"
    elf, bundle = output / "init.elf", output / "root.bnd"
    link_flags = ["-nostdlib", "-z", "noexecstack", "-T", str(linker), "-o", str(elf)]
    if args.program in ("uacpi", "firmware-probe", "ps2-probe"):
        link_flags.append("--gc-sections")
    commands += [["ld", *link_flags, *map(str, objects)]]
    pack = [sys.executable, str(packer), str(elf), str(bundle)]
    if children:
        tail = output / "tail.bin"
        tail.write_bytes(bundle_tail(output, [child["name"] for child in children]))
        pack += ["--opaque-tail", str(tail)]
    commands.append(pack)
    with (output / "build.log").open("w") as log:
        for command in commands:
            log.write(json.dumps(command) + "\n")
            log.flush()
            subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
    # compiler .d文件核实际项目include闭包，不依赖命令行表面上只有一个-I。
    dependency_pairs = list(zip(objects, sources))
    for child in children:
        dependency_pairs.append((child["objects"][0], child["sources"][0]))
        dependency_pairs.append((child["objects"][1], child["sources"][2]))
        dependency_pairs += list(zip(child["extra_objects"], child["extra"]))
    used_abi_headers = set()
    for obj, source in dependency_pairs:
        dependencies = obj.with_suffix(".d").read_text().replace("\\\n", " ").split(":", 1)[1].split()
        for dependency in dependencies:
            path = Path(dependency).resolve()
            if path == source:
                continue
            if path.is_relative_to(abi / "include"):
                used_abi_headers.add(path.relative_to(abi / "include").as_posix())
                continue
            if path.is_relative_to(UACPI_ROOT):
                continue
            if path.is_relative_to(ROOT / "runtime/src"):
                continue
            if path.is_relative_to(ROOT / "drivers"):
                continue
            if path in [item.resolve() for item in declared_private]:
                continue
            # 编译器的标准C头是toolchain输入，不是Zero私有头。
            if path.is_relative_to("/usr"):
                continue
            raise ValueError("undeclared include dependency: " + str(path))
    undeclared = sorted(used_abi_headers - set(manifest["headers"]))
    if undeclared:
        raise ValueError("undeclared ABI snapshot header: " + ", ".join(undeclared))
    record = {"abi_manifest_sha256": sha(abi / "manifest.json"),
              "sources": {(str(p.relative_to(ROOT)) if p.is_relative_to(ROOT) else str(p)): sha(p)
                          for p in sources + [linker]
                          + [item for child in children for item in child["sources"] + child["extra"]]},
              "program": args.program, "bad_expectation": args.bad_expectation,
              "expect_no_mouse": args.expect_no_mouse,
              "bad_rights": args.bad_rights, "peer_death": args.peer_death,
              "bad_peer_death": args.bad_peer_death,
              "peer_waiter": args.peer_waiter,
              "bad_peer_waiter": args.bad_peer_waiter,

              "packer": {"path": str(packer), "sha256": sha(packer),
                         "abi_h_sha256": sha(packer.parent.parent / "include/zero/abi.h")},
              "compiler": subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0],
              "artifacts": {"init.elf": sha(elf), "root.bnd": sha(bundle)}}
    for child in children:
        record["artifacts"][child["name"] + ".elf"] = sha(output / (child["name"] + ".elf"))
    if children:
        record["artifacts"]["tail.bin"] = sha(output / "tail.bin")
    (output / "manifest.json").write_text(json.dumps(record, indent=2) + "\n")
    print("ones build:", bundle)

if __name__ == "__main__":
    main()
