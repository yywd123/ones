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

联合 smoke 需要先由 Zero Scaffold 生成一次 `build-inputs`，再传入该目录和 OVMF。命令与证据见 `PLAN.md`；输出只写入 `out/`。

ones 目前仍处于实验阶段，不承诺跨 Zero 提交或跨版本兼容。ABI 身份由 Zero 的契约文档拥有；snapshot manifest 只绑定本次构建输入。
