# ones

Zero 的官方用户态项目。

ones 不是 Kernel 的第二份实现，而是一组可替换的用户态组件：`init`、runtime/SDK、服务、driver 和应用。组件通过 Zero 的实验性公开 ABI 组合成可启动、可观察、可使用的系统环境。

当前阶段

- `ONS-001` 已有首个可运行切片：独立构建的 ones init 读取公开单调时钟并退出。
- 构建只接收显式 ABI snapshot，不回退到 Zero 的源码 include。
- 联合 smoke 复用 Zero Scaffold 的 production runner；QEMU 生命周期不在 ones 复制一份。
- Doom 是首个拟议应用目标，尚未开始移植。

目录

- `init/src/`：ones init及其链接布局
- `runtime/src/`：共享用户态启动入口；按真实消费者逐步补runtime
- `drivers/ps2/src/`：PS/2私有解析；尚未接硬件
- `services/firmware_service/src/`：ACPI table directory的Python host实验；尚未构建为Zero用户态服务
- `tests/process_probe/src/`：独立父子进程测试成员，不进入普通init
- `tools/export_abi.py`：从指定 Zero 工作树导出本次消费者需要的公开头快照
- `tools/build.py`：使用快照独立构建 init 与 bundle
- `tools/gen_compile_commands.py`：从现有 ABI 快照和构建日志生成根目录 `compile_commands.json` 供 clangd 使用
- `tools/smoke.py`：调用 Zero 的现有 Scaffold runner 做联合启动验收
- `tools/verify_device_producer.py`：host uACPI PNP0501 发现原型（只读表，不产生硬件 effect）
- `tests/`：ones 自身的边界测试
- `third_party/uacpi/`：uACPI submodule（MIT，pin `9c9b26d`），只作为 firmware_service 的构建输入
- `PLAN.md`：唯一推进顺序
- `doc/progress.md`：本轮证据、复跑命令与待确认项；不另建执行顺序

最小流程

```sh
python3 tools/export_abi.py --zero ../zero --output out/abi-initial
python3 tools/build.py --abi out/abi-initial --packer ../zero/scripts/pack-root-bundle.py
```

clangd（生成根目录 `compile_commands.json`，默认挑 `out/abi-*` 中 header 最全的快照）：

```sh
python3 tools/gen_compile_commands.py
python3 tools/gen_compile_commands.py --abi out/abi-syscall-arch-20261227 --define IGFX_PROBE_FLIP_EVENTS=1
```

联合 smoke 需要先由 Zero Scaffold 生成一次 `build-inputs`，再传入该目录和 OVMF。命令与证据见 `PLAN.md`；输出只写入 `out/`。

交互跑 panel（看一眼 os-terminal）

```sh
python3 tools/run.py                    # 默认 panel：1280x800 全屏终端，常驻
python3 tools/run.py --kernel-rebuild   # zero 改了内核代码才需要（约 3~5 分钟）
python3 tools/run.py --accel tcg        # 没有 /dev/kvm 时自动回退，也可显式指定
```

`tools/run.py` 的内核不是“随便拿最新一个 build-inputs”：它从
`../zero/output/scaffold-results/debug/*/build-inputs` 里挑最新的、manifest 里变体为
`*-external-root` 或 `*-vtd-deny-all` 且不是 `-smoke-iN` / `-root-template` 的 production lane
（读 manifest 的 `kernel_closure.artifacts.efi.path`）。production 内核已改为 LoadFile2 外部
Root Bundle，不读 SFS；integration lane（`QEMU_INTEGRATION_TEST=1`，找 `\EFI\ZERO\TEST.MF`）
不能配 ones。挑不到时会自动跑 `scaffold debug production-unisolated-smoke` 重新产出一个。

ESP 布局：`out/run/esp/efi/boot/bootx64.efi` 是 Zero 的 pxe_provider 替身，
`out/run/esp/ZERO.EFI` 是内核，`out/run/esp/ROOT.BND` 是 ones 的 bundle；
串口日志 `out/run/serial.log`、COM2 日志 `out/run/com2.log`。

ones 目前仍处于实验阶段，不承诺跨 Zero 提交或跨版本兼容。ABI 身份由 Zero 的契约文档拥有；snapshot manifest 只绑定本次构建输入。

## 许可证

项目自有内容采用 `GPL-3.0-only`，条款见 `LICENSE` 和 `LICENSES/GPL-3.0-only.txt`。第三方内容保留各自上游许可证：`third_party/uacpi/` 为 MIT；`tests/fb_probe/src/font8x16.h` 的字形来自 WTFPL v2 的 gohufont；`tests/module_panel/os-terminal/` 依赖的外部 crate 按各自许可证分发。
