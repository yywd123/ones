# DEC-001 public completion审计

本文是候选审计，不是已确认的ABI契约；不改变Zero或ones运行时。

## 要解决的矛盾

ones需要让外部runner判断用户态事务是否完成，不能只看root进程退出。现有root terminal dump由Zero transport提供，适合回答“root发生了什么”；它不应替代用户态服务对业务结果的声明。若把dump中的`main_status`直接当业务结果，root可以绕过用户态断言而获得看似成功的结果，语义owner就错位了。

## 当前证据

- `tools/smoke.py`设置`ZERO_PRODUCTION_EXPECT=root-terminal-facts`，并从`receipt/serial.log`解码Zero dump；当前runner的完成判断仍属于启动/终态诊断。
- `tests/process_probe/src/parent.c`已经使用公开endpoint发送和接收typed字段，并以用户态断言区分正常结果、错误回复、无权请求和owner-death；这些字段目前只被root进程内部消费，尚未交付给外部runner。
- 因此当前IPC证人证明了用户态可以消费公开通信，但没有证明外部验收者能在不读取Kernel dump语义的情况下得到typed completion。

## 候选方向

### A：复用已有公开endpoint，交付有界typed completion

root中的测试/服务client可向guest内的completion endpoint发送有界typed记录。但host runner没有guest process/capability namespace，不能直接执行这个endpoint的RECEIVE；该候选还缺获授权的guest输出消费者及guest→host transport桥，不能称端到端交付已可用。

收益是guest内部可复用endpoint和capability authority，不新增Kernel测试syscall；业务结果由用户态producer拥有。代价除交付、关闭和提交语义外，还包括真实输出设备authority、桥接消费者和host独立parser；仅有endpoint handle不能消除这些成本。

### B：让runner读取root用户态的共享completion buffer

root写一块受限共享内存，runner从既有证据路径读取记录。

收益是记录结构可扩展。代价是新增buffer ownership、发布/可见性、复用、关闭和崩溃语义；它不能在没有确认这些边界前成为默认路径。共享buffer还容易把“写入完成”误当“事务提交完成”。当前不建议。

### C：新增Kernel completion syscall或测试后门

Kernel主动收集并发布root业务结果。

这会把userspace policy和结果语义拉进Kernel，违反当前owner边界；也会使Kernel diagnostic transport同时成为semantic-result owner。当前拒绝。

## 当前建议

先调查真实guest→host输出链，不预选endpoint为完整transport；A仅是guest内部候选。保持Zero已暂停的Root自述fallback/报告对象提案不激活。需要先确认四个契约事实：

1. completion endpoint的创建者和交付者；
2. completion record的最小字段、identity和最大长度；
3. producer提交后关闭、重复提交、缺失提交和client/service死亡的结果；
4. runner读取的公开来源，以及如何证明它没有使用Kernel dump中的业务结论。

## 必须先红的证人

- 正常typed completion能使runner通过；
- root只退出、不提交completion必须失败；
- 提交错误identity或错误记录必须失败；
- 重复提交必须按确认语义拒绝或明确收敛，不能取第一条碰巧通过；
- service/client死亡和completion endpoint关闭必须得到确定失败类别；
- 删除或篡改Kernel diagnostic dump中的业务相关字段，不能改变completion verdict。

这些证人需要确认completion schema和owner后才能实现；当前不把已有`WAIT`记录、endpoint reply或root terminal dump任意提升为正式public completion。
