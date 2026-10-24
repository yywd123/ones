# ones 工作指南

先读`README.md`与`PLAN.md`。当前状态和唯一任务顺序由`PLAN.md`拥有，不从聊天记录推断。

- 中文沟通、文档与自有注释；保留源码标识符。
- 不设统一顶层`src/`；各模块独立拥有`src/`，例如`init/src/`、`runtime/src/`、`drivers/ps2/src/`。共享代码归明确模块owner，测试成员归测试模块；移动时同步构建、文档和证据入口，旧产物保留原identity。
- Zero拥有Kernel ABI；ones只消费显式导出的公开输入，不include Zero私有头、不直接复用Kernel内部结构。
- ones拥有用户态runtime、服务、driver与应用组织；官方身份不提供额外authority。
- 改公共契约、ownership、生命周期或并发协议前先展示反例、候选与失败语义，取得维护者确认。
- 不整树迁移Zero的`user/`，不复制一份长期维护的ABI或QEMU生命周期实现。
- 每个切片必须实际构建与运行；host测试、真实QEMU、真机证据分别报告。负证必须命中具体断言，不把timeout/panic冒充预期失败。
- 输入与产物写入`out/`，记录精确摘要。snapshot不表示稳定ABI；dirty结果不称clean milestone。
- 不删除、覆盖既有工作；不自动拉取依赖，不擅自commit、push、创建远端或修改许可证。

当前命令入口：`python3 tools/build.py --help`、`python3 tools/smoke.py --help`。
边界测试需先按README导出并构建：`python3 -m unittest discover -s tests -v`。
