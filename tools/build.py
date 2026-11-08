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

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--abi", required=True, type=Path)
    parser.add_argument("--packer", required=True, type=Path)
    parser.add_argument("--output", type=Path, default=ROOT / "out/build")
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--program", choices=("initial", "child-wait", "ipc-probe", "device-probe", "device-claim", "uacpi", "firmware-probe", "publish-probe", "pci-window-probe", "ps2-probe"), default="initial")
    parser.add_argument("--bad-expectation", action="store_true")
    parser.add_argument("--bad-rights", action="store_true")
    parser.add_argument("--peer-death", action="store_true")
    parser.add_argument("--bad-peer-death", action="store_true")
    parser.add_argument("--peer-waiter", action="store_true")
    parser.add_argument("--bad-peer-waiter", action="store_true")

    args = parser.parse_args()
    if args.bad_rights and args.program not in ("ipc-probe", "device-claim"):
        parser.error("--bad-rights requires ipc-probe or device-claim")
    if args.peer_death and args.program != "ipc-probe":
        parser.error("--peer-death requires ipc-probe")
    if args.bad_peer_death and not args.peer_death:
        parser.error("--bad-peer-death requires --peer-death")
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
    sources = [ROOT / "runtime/src/x86_64/start.S",
        ROOT / "runtime/src/syscall.c", ROOT / "init/src/main.c"]
    if args.program in ("uacpi", "firmware-probe", "device-claim", "ps2-probe"):
        sources.append(ROOT / "runtime/src/uacpi_osl.c")
        if args.program in ("firmware-probe", "device-claim", "ps2-probe"):
            sources.append(ROOT / "runtime/src/firmware_discovery.c")
        if args.program == "ps2-probe":
            sources.append(ROOT / "runtime/src/ps2_discovery.c")
        sources.extend(UACPI_SOURCES)
        flags += ["-I" + str(UACPI_ROOT / "include"),
                  "-I" + str(ROOT / "runtime/src"),
                  "-Os", "-ffunction-sections", "-fdata-sections",
                  "-DONES_UACPI=1"]
    child_sources = []
    if args.program == "device-probe":
        sources[2] = ROOT / "tests/device_probe/src/main.c"
    elif args.program == "device-claim":
        sources[2] = ROOT / "tests/device_claim_probe/src/main.c"
        child_sources = [ROOT / "tests/device_claim_probe/src/child.c",
            ROOT / "tests/process_probe/src/child.ld",
            ROOT / "tests/process_probe/src/start.S"]
    elif args.program == "firmware-probe":
        sources[2] = ROOT / "tests/firmware_probe/src/main.c"
    elif args.program == "publish-probe":
        sources[2] = ROOT / "tests/publish_probe/src/main.c"
    elif args.program == "ps2-probe":
        sources[2] = ROOT / "tests/ps2_probe/src/main.c"
    elif args.program == "pci-window-probe":
        sources[2] = ROOT / "tests/pci_window_probe/src/main.c"
        child_sources = [ROOT / "tests/pci_window_probe/src/child.c",
            ROOT / "tests/process_probe/src/child.ld",
            ROOT / "tests/process_probe/src/start.S"]
    elif args.program not in ("initial", "uacpi"):
        sources[2] = ROOT / "tests/process_probe/src/parent.c"
        child_sources = [ROOT / "tests/process_probe/src/child.c", ROOT / "tests/process_probe/src/child.ld",
            ROOT / "tests/process_probe/src/start.S"]
        if args.program == "ipc-probe":
            flags += ["-DONES_IPC_PROBE=1"]
            if args.peer_waiter:
                flags += ["-DONES_PEER_DEATH_WAITER=1"]

    if child_sources:
        with (output / "child-build.log").open("w") as log:
            for command in ([args.cc, *flags, "-c", str(child_sources[0]), "-o", str(output / "child.o")],
                [args.cc, *flags, "-c", str(child_sources[2]), "-o", str(output / "child-start.o")],
                ["ld", "-nostdlib", "-z", "noexecstack", "-T", str(child_sources[1]), "-o", str(output / "child.elf"),
                    str(output / "child-start.o"), str(output / "child.o")],
                ["objcopy", "-O", "binary", str(output / "child.elf"), str(output / "child.bin")]):
                subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
        data = (output / "child.bin").read_bytes()
        if not 0 < len(data) <= 4096:
            raise ValueError("child image exceeds probe budget")
        (output / "child_image.h").write_text("static const unsigned char child_image[] = {"
            + ",".join(str(byte) for byte in data) + "};\n")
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

    objects = [output / (Path(source).stem + ".o") for source in sources]
    commands = [[args.cc, *flags, "-c", str(source), "-o", str(obj)]
                for source, obj in zip(sources, objects)]
    linker = ROOT / "init/src/x86_64/init.ld"
    elf, bundle = output / "init.elf", output / "root.bnd"
    link_flags = ["-nostdlib", "-z", "noexecstack", "-T", str(linker), "-o", str(elf)]
    if args.program in ("uacpi", "firmware-probe", "device-claim", "ps2-probe"):
        link_flags.append("--gc-sections")
    commands += [["ld", *link_flags, *map(str, objects)],
                 [sys.executable, str(packer), str(elf), str(bundle)]]
    with (output / "build.log").open("w") as log:
        for command in commands:
            log.write(json.dumps(command) + "\n")
            log.flush()
            subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT, timeout=60)
    # compiler .d文件核实际项目include闭包，不依赖命令行表面上只有一个-I。
    dependency_pairs = list(zip(objects, sources))
    if child_sources:
        dependency_pairs.append((output / "child.o", child_sources[0]))
        dependency_pairs.append((output / "child-start.o", child_sources[2]))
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
            if child_sources and path == output / "child_image.h":
                continue
            # 编译器的标准C头是toolchain输入，不是Zero私有头。
            if path.is_relative_to("/usr"):
                continue
            raise ValueError("undeclared include dependency: " + str(path))
    undeclared = sorted(used_abi_headers - set(manifest["headers"]))
    if undeclared:
        raise ValueError("undeclared ABI snapshot header: " + ", ".join(undeclared))
    record = {"abi_manifest_sha256": sha(abi / "manifest.json"),
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in sources + [linker] + child_sources},
              "program": args.program, "bad_expectation": args.bad_expectation,
              "bad_rights": args.bad_rights, "peer_death": args.peer_death,
              "bad_peer_death": args.bad_peer_death,
              "peer_waiter": args.peer_waiter,
              "bad_peer_waiter": args.bad_peer_waiter,

              "packer": {"path": str(packer), "sha256": sha(packer),
                         "abi_h_sha256": sha(packer.parent.parent / "include/zero/abi.h")},
              "compiler": subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0],
              "artifacts": {"init.elf": sha(elf), "root.bnd": sha(bundle)}}
    if child_sources:
        record["artifacts"]["child.bin"] = sha(output / "child.bin")
    (output / "manifest.json").write_text(json.dumps(record, indent=2) + "\n")
    print("ones build:", bundle)

if __name__ == "__main__":
    main()
