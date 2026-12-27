#!/usr/bin/env python3
"""生成给 clangd 用的 compile_commands.json。

优先复用 out/**/build.log 中的真实编译命令（按源文件取最新一次构建，并把旧
ABI snapshot 的 include 路径换成当前 --abi 快照）；没被任何构建日志覆盖的源文件
用同一套 freestanding 标志和当前 ABI 快照合成一条。默认写到仓库根目录，clangd
打开仓库内任意源文件时会自动向上找到它。
"""
import argparse
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ABI = ROOT / "out/abi-syscall-arch-20261227"

SOURCE_ROOTS = (
    "init",
    "runtime",
    "drivers",
    "tests",
    "services",
    "registry",
    "third_party/uacpi/source",
)


def sha(path):
    import hashlib
    return hashlib.sha256(path.read_bytes()).hexdigest()


def choose_abi(explicit):
    if explicit is not None:
        abi = explicit.resolve()
        if not (abi / "manifest.json").is_file():
            raise SystemExit(f"ABI snapshot has no manifest.json: {abi}")
        return abi
    candidates = []
    for manifest_path in (ROOT / "out").glob("abi-*/manifest.json"):
        try:
            manifest = json.loads(manifest_path.read_text())
            score = (len(manifest.get("headers", {})), manifest_path.stat().st_mtime)
            candidates.append((score, manifest_path.parent))
        except (OSError, ValueError):
            pass
    if candidates:
        return max(candidates)[1].resolve()
    if (DEFAULT_ABI / "manifest.json").is_file():
        return DEFAULT_ABI.resolve()
    raise SystemExit(
        "no ABI snapshot found; run "
        "python3 tools/export_abi.py --zero ../zero --consumer device --output out/abi-device "
        "or pass --abi <snapshot>"
    )


def source_files():
    files = set()
    for relative_root in SOURCE_ROOTS:
        root = ROOT / relative_root
        if not root.is_dir():
            continue
        for suffix in ("*.c", "*.S"):
            files.update(root.rglob(suffix))
    return sorted(path.resolve() for path in files if "os-terminal/target" not in path.parts)


def normalize_log_args(command, abi):
    """把 build.log 里的旧 ABI include 换成当前快照，并去掉只给构建系统看的输出参数。"""
    out = []
    i = 0
    while i < len(command):
        arg = command[i]
        if arg == "-MMD":
            i += 1
            continue
        if arg == "-o":
            i += 2
            continue
        if arg.startswith("-I"):
            inc = arg[2:]
            if not inc and i + 1 < len(command):
                inc = command[i + 1]
                i += 1
            path = Path(inc)
            if "/out/abi-" in str(path) and path.name == "include":
                inc = str(abi / "include")
            out.append("-I" + inc)
            i += 1
            continue
        out.append(arg)
        i += 1
    return out


def harvested_commands(abi):
    """返回 source -> 最新一条可用编译命令。"""
    by_source = {}
    for log_path in sorted((ROOT / "out").rglob("build.log"),
                           key=lambda p: p.stat().st_mtime):
        try:
            lines = log_path.read_text(errors="replace").splitlines()
        except OSError:
            continue
        for line in lines:
            try:
                command = json.loads(line)
            except (ValueError, TypeError):
                continue
            if not isinstance(command, list) or "-c" not in command:
                continue
            try:
                ci = command.index("-c")
                source = Path(command[ci + 1]).resolve()
            except (ValueError, IndexError, OSError):
                continue
            if not source.is_file() or not source.is_relative_to(ROOT):
                continue
            by_source[source] = normalize_log_args(command, abi)
    return by_source


def fallback_command(source, abi, defines):
    flags = [
        "-std=gnu2x", "-O2", "-Wall", "-Wextra", "-ffreestanding",
        "-nostdlib", "-fno-pie", "-fno-pic", "-fno-stack-protector",
        "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-m64",
        "-I" + str(abi / "include"),
        "-I" + str(ROOT / "runtime/src"),
        "-I" + str(ROOT / "drivers/ps2/src"),
        "-I" + str(ROOT / "drivers/igfx/src"),
        "-I" + str(ROOT / "drivers/igfx/src/gen9"),
        "-I" + str(ROOT / "tests/fb_probe/src"),
        "-I" + str(ROOT / "third_party/uacpi/include"),
    ]
    if source.is_relative_to(ROOT / "third_party/uacpi"):
        flags += ["-I" + str(ROOT / "third_party/uacpi/include"),
                  "-I" + str(ROOT / "runtime/src"),
                  "-Os", "-ffunction-sections", "-fdata-sections",
                  "-DONES_UACPI=1"]
    flags += [f"-D{name}" for name in defines]
    return ["gcc", *flags, "-c", str(source)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--abi", type=Path,
                        help="ABI snapshot 目录（默认取 out/abi-* 中最新的 manifest）")
    parser.add_argument("--output", type=Path,
                        default=ROOT / "compile_commands.json",
                        help="输出路径（默认仓库根目录 compile_commands.json）")
    parser.add_argument("--define", action="append", default=[],
                        help="追加到所有编译命令的额外宏，例如 IGFX_PROBE_FLIP_EVENTS=1")
    args = parser.parse_args()

    abi = choose_abi(args.abi)
    manifest = json.loads((abi / "manifest.json").read_text())
    for name, expected in manifest.get("headers", {}).items():
        path = abi / "include" / name
        if not path.is_file() or sha(path) != expected:
            raise SystemExit(f"ABI snapshot identity mismatch: {name}")

    harvested = harvested_commands(abi)
    entries = []
    harvested_count = 0
    for source in source_files():
        command = harvested.get(source)
        if command is not None:
            harvested_count += 1
            command = list(command)
            extra_defines = [f"-D{define}" for define in args.define
                             if f"-D{define}" not in command]
            if extra_defines and "-c" in command:
                at = command.index("-c")
                command[at:at] = extra_defines
            else:
                command += extra_defines
        else:
            command = fallback_command(source, abi, args.define)
        entries.append({
            "directory": str(ROOT),
            "file": str(source),
            "arguments": command,
        })

    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(entries, indent=2, ensure_ascii=False) + "\n")
    print(f"compile_commands.json: {output}")
    print(f"abi: {abi}")
    print(f"entries: {len(entries)} (from build logs: {harvested_count}, synthesized: {len(entries) - harvested_count})")


if __name__ == "__main__":
    main()
