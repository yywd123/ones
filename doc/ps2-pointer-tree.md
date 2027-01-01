# 需求树：PS/2 指针输入与共享控制器（G-INPUT-2）

状态：`PROPOSED`（两个 authority/机制决定待维护者确认）

上级：ones `PLAN.md` 的 `ONS-005`；与 `doc/ps2-input-tree.md`（`G-INPUT-1`，键盘）并列。
Zero 侧的设备 authority 正文归 `zero:doc/roadmap/device-authority.md` 与
`zero:doc/roadmap/legacy-io-multirange-tree.md`；本文件只写 ones 侧需求与候选判断。

## G-INPUT-2

用户态能把 PS/2 指针当作第二个输入源使用：键鼠由**同一个控制器 owner** 服务，
指针事件与键盘事件走同一条有界通道到达客户端；指针的错位/溢出/断连不会产生失控位移或永久按下。

## 状态（2026-11-21）

指针切片已在 resource grant 模型下落地（不再是 claim）。T-PTR-2/3/4/5 完成，
T-PTR-1（Kernel 的 PS2_MOUSE backend）**撤回**：授权改成"root 从 IRQ 根空间切出
IRQ 12 的 leaf"，内核不需要认识鼠标这一类设备，也就没有形状表要加。

`R-PTR-*` 的验收判据已按 grant 形状重述（见各条的证据行）。旧的 `C-PTR-*`/`D-IN-*`
里 claim 形状的结论作废，`D-IN-2a`（双线程 + 单一读锁）与 `D-IN-3B`（事件加 kind）
按原样实现。

## 需求

### R-PTR-1 控制器通道仍只有一个 owner

    父：G-INPUT-2
    状态：已满足（grant 形状）
    验收：0x60/0x64 与两路 IRQ 都由同一个驱动进程持有——四个 leaf（PIO 0x60、
          PIO 0x64、IRQ 1、IRQ 12）各 CREATE 后 INSTALL 进同一进程；同一区间重复
          CREATE 得 -EBUSY，四份句柄互不相同。
    约束：C-PTR-1、C-PTR-2
    证据：`tests/ps2_probe/src/main.c`（105/108/143/146 = -EBUSY 负例，109/115/147
          = 句柄不许相同），guest 正向 `out/smoke-ps2-mouse6/`。

### R-PTR-2 鼠标字节只经 AUX 通道且不互吃

    父：G-INPUT-2
    状态：已满足
    验收：任何一次投递都把输出缓冲读干，并按 status bit5 把字节分给键盘或鼠标解析器；
          AUX 字节不得进入键盘解析器，反之亦然。
    证据：`ones_ps2_take()` 带出来源、`drain_port()` 在同一把端口锁内路由；
          host：`tests/test_ps2_controller.py` 第 4 条（poll 拒绝 AUX 且不取走），
          第 9/10/11 条（0xA8 + config bit1 + 0xD4 前缀的 AUX 命令；AUX 回复走错
          通道时必须失败）。guest：`out/smoke-ps2-mouse-nokey/`（只注入鼠标 →
          键盘侧报 60「零投递」，指针侧有移动事件）。
    未覆盖：一次投递里键鼠字节交错的极端时序（QEMU 下可构造性未知）。

### R-PTR-3 指针事件有界且同步可恢复

    父：G-INPUT-2
    状态：已满足
    验收：3 字节 packet 按 bit3 同步；bit6/bit7 overflow 时丢弃该 packet 并计数，
          不产生位移；错位后最多丢弃到下一个同步字节；空包不产事件。
    约束：C-PTR-3
    证据：`drivers/ps2/src/pointer.c` + `tests/test_ps2_pointer.py`（失步字节、
          半包、溢出整包丢弃、空包、交付失败计 dropped）；guest 侧
          `--send-mouse 0,0` → 指针角色 83（有投递、无位移），证明"空包不是移动"。

### R-PTR-4 事件源生命周期对客户端可见

    父：G-INPUT-2
    状态：已满足
    验收：driver 退出后客户端能从通道观察到关闭（`endpoint_receive` 返回关闭类错误），
          而不是靠自己的 deadline 收尾。
    证据：root 在驱动进程退出后 `SHUTDOWN_SEND`；client 的收尾码 74/75/76/77 只在
          "判据不满足"时出现，正向 `out/smoke-ps2-mouse6/` 走的是关闭路径。

### R-PTR-5 第二路 IRQ 不引入忙等

    父：G-INPUT-2
    状态：已满足
    验收：等待两路 IRQ 时 CPU 不空转；单次唤醒的工作量有界；没有"两路都等不到"的
          自旋路径。
    约束：C-PTR-4
    证据：两个线程各自阻塞在自己的 `IRQ_WAIT`（带 deadline），没有轮询状态端口的路径；
          自旋只出现在端口锁临界区（`port_lock`，持有者只做有限字节的读与分发）。
          完成判据只依赖共享状态，所以"一路永远不来"表现为对侧在自己的预算内报错，
          而不是空转。

### R-PTR-6 事件记录设备中立

    父：G-INPUT-2
    状态：已满足
    验收：同一客户端能区分 key 与 pointer 事件；增加鼠标不需要重定义已发布的键盘记录
          形状（additive）。
    证据：`drivers/ps2/src/event.h`：`kind` 区分 KEY/POINTER，指针载荷（dx/dy/buttons）
          追加在记录末尾；client 分别判定 `kind == KEY` 的 press/release 与
          `kind == POINTER` 的位移。

## 约束

- `C-PTR-1` 键鼠 authority 不拆分控制器通道：端口只能由一个 claim 持有，鼠标只拿 IRQ。
- `C-PTR-2` 不为鼠标扩大端口范围（不得用 0x60 长度 5 覆盖 0x61..0x63）。
- `C-PTR-3` 指针事件不引入 DMA、共享内存或第二个通道；仍走同一条有界 endpoint。
- `C-PTR-4` 不为"等两路 IRQ"改公共 ABI，除非出现第二个真实需要该形状的驱动。
- `C-PTR-5` 事件记录的扩展必须是 additive；改已有字段语义要单独裁决。

## 假设与失效条件

- `A-PTR-1` **已确认**（T-PTR-0）：QEMU q35 暴露 `PNP0F13`，`_CRS` 为 IRQ12 edge/high、
  无 PIO 窗口；同一进程里 `PNP0303` 的 0x60/0x64 + IRQ1 形状不变。
  证据：`out/smoke-ptr0/`（不带注入跑到 driver 的 0x3c，说明 160/161/162/163 都没触发）、
  `out/smoke-ptr0-key/`（`main_source=thread-exit`）。
  失效时：不伪造发布。
- `A-PTR-2` AUX 与键盘共用输出缓冲，status bit5 足以路由。
  失效：出现无法按 bit5 区分的控制器 → 需要改控制器抽象。
- `A-PTR-3` "同一进程两个 claim"足以表达"一个控制器 owner"。
  失效：出现第二个 policy domain 要独立持鼠标 → 回到 D-IN-1 重开。

## 非目标

- `N-PTR-1` 不做滚轮/4 字节 packet、typematic、扫描集切换、热插拔。
- `N-PTR-2` 不做 USB HID、串口 mouse、多点触控等其它指针设备。
- `N-PTR-3` 不做焦点/路由/布局（`ONS-003-E`）；本树只到"事件到达单一客户端"。
- `N-PTR-4` 不做多指针/多座席/多客户端分发。
- `N-PTR-5` 不做真机验证。

## 候选与决策

### D-IN-1 键鼠共主的 authority 形状

| 候选 | 上游消费 | 下游要求 / 代价 | 失败语义 | 撤回条件 |
|---|---|---|---|---|
| **A 两 claim 同进程**（推荐） | 现有 claim ABI；`pio_lease` 端口独占 | root 保证两个 claim 装进同一进程；鼠标 backend 只 route IRQ12 | 第二个进程拿鼠标只得到 IRQ12、拿不到字节（不产生错误输入，只是无效） | 出现要独立持鼠标的 policy domain |
| B 聚合 controller claim | 需要 claim 支持多 IRQ + 聚合身份 | 身份必须由两个 ACPI 设备派生，Kernel 读不了 `_CRS`，只能 root 担保；等于给"派生设备"再开一身份类别 | 身份诚实性下降；ABI 变大 | 有第二个设备族也需要聚合时再议 |
| C Kernel 强制两 claim 同进程 | 需要 `pio_lease` 暴露 owner 查询 + 跨 claim 检查 | 只把 root 的组合规则下沉，安全属性没有变化 | 多一份 Kernel 状态与负例 | A 的记录方式被证明会被误用时 |

推荐 A：安全属性（通道独占）已由 `pio_lease` 保证；"同一进程"是组合规则，写在 root 侧即可。
B/C 都是为了让机制看起来更整齐而扩大核心，收益不抵成本。

~~结论（2026-11-15）：取 A~~ —— **已被取代**。维护者在同一天指出：Kernel 不应理解设备类别，
方向改为"内核只做资源仲裁，设备描述与匹配归用户态注册表，范围授权用 cap 表达"
（`zero:doc/roadmap/kernel-resource-arbitration.md`，`PROPOSED`）。因此 A/B/C 三个候选
连同"一个 claim 只能持一个 IRQ"这个问题整体作废：内核那时只仲裁"0x60/0x64 归谁、IRQ12 归谁"，
键鼠共主就是两次 resource grant 派生，不需要设备级规则。鼠标切片暂停，等该裁决确认。

### D-IN-2 两路 IRQ 的等待形状

| 候选 | 上游 | 下游义务 | 代价 | 撤回条件 |
|---|---|---|---|---|
| **a 双线程 + 单一读锁**（推荐） | 现有 IRQ_WAIT（每线程一路） | 读缓冲必须加锁且按键鼠字节路由；两线程都要处理"自己的投递读到对方的字节" | 驱动内锁 + 线程；无 ABI 变化 | 锁被证明是瓶颈或死锁源 |
| b waitset 增加 IRQ source kind | 新公共 source kind + Kernel 等待面 | 驱动可单线程事件循环；但 dispatcher 等的是 endpoint，不是 IRQ | 公共 ABI 扩展 + Kernel 等待机制 | 出现第二个需要单线程等多路 IRQ 的驱动 |
| c 单线程非阻塞轮询两路 | 现有 syscall | 忙等或引入自旋预算 | CPU 浪费、延迟不可控 | 永远不推荐 |

推荐 a。注意 b 的"未来消费者"论证不成立：`ONS-003-E` 的 dispatcher 等的是 **endpoint readable**
（waitset 已支持），不会直接持 IRQ。唯一会想要 b 的是驱动自己，而驱动可以用两个线程。

**结论（2026-11-15 维护者按计划放行）**：取 a；waitset 不加 IRQ source。

### D-IN-3 事件记录是否设备中立

    现状：ones_ps2_event_t = { sequence, kind, code, flags, dropped }，`kind` 已落地
          （`ONES_PS2_EVENT_KIND_KEY`），键码仍是 Set 2 原始值，client 自己知道 0x1c == 'a'。
    候选：
      A 保持原样，鼠标用不重叠的 code 段（推荐给"只有这一代设备"）
      B 加 kind（KEY/POINTER）+ 保持 Set-2 码（推荐）
      C 现在就把键码换成 HID usage/统一键码空间
    选择 B：鼠标事件必须能区分，kind 是 additive；键码仍用 Set-2 原始值，因为
    布局/映射明确不在本树（N-PTR-3），只有一个键盘实现。
    重开条件：出现第二个键盘类设备，或 dispatcher 要求跨设备统一键码 → 走 C。
    2027-01-01 更新：USB HID 第二源已落地，已执行 C（Set 2 → HID usage；
    driver emit 前转换，消费者 keymap 改用 HID usage）。

### D-IN-4 指针注入通道

    候选：QMP `input-send-event`（rel/btn）/ 伪造字节写端口 / 复用 send-key。
    选 QMP：伪造字节等于绕过被测路径（违反 `C-INPUT-2` 的同类原则）；send-key 不产生指针事件。
    代价：scaffold runner 增加同族的 opt-in 注入（与 send-key 共用 session 与断开规则）。

## 未来消费者视图（判断今天选型是否可扩展）

| 未来消费者 | 它真正需要什么 | 今天的选型是否够 | 不够时的重开点 |
|---|---|---|---|
| `ONS-003-E` dispatcher | 一条 endpoint 上有界事件源 + 关闭语义 + 区分 key/pointer | 够（D-IN-2a、D-IN-3B） | 要在同一进程内聚合多个**驱动**时，需 source id |
| `ONS-004` Doom 输入 | 键码语义（WASD/方向/esc）与按下状态 | 够（F 树已给 press/release） | 要布局/映射时归 dispatcher |
| `ONS-006` compositor | 只消费 pointer 位置/按钮 | 够 | 要绝对坐标/抓取语义时另开树 |
| 第二个输入设备（HID 等） | 设备无关事件记录 | 部分（kind 已中立，code 空间仍设备相关） | 出现时走 D-IN-3C |
| 多客户端分发 | 谁拿到事件 | 不够（单 client） | 属 dispatcher 的焦点问题，不在本树 |

## 切片

    T-PTR-0  guest 读 PNP0F13（只读）：断言 IRQ12 edge/high、无 PIO；不存在则停
             —— 已完成：发现入口改成一次走查取两个设备（`ones_firmware_discover_ps2`），
             断言在 `tests/ps2_probe/src/main.c`（160 缺席 / 161 有 IO / 162 IRQ 不符 /
             163 触发或极性不符）。
    T-PTR-1  Kernel：class/instance 常量 + PS2_MOUSE backend（valid/prepare 只 route IRQ12）
             —— **撤回**：授权改成 IRQ leaf 的 CREATE/INSTALL，内核只仲裁范围，
             不需要认识鼠标这一类设备。反例（鼠标 claim 走 COM2 分支得 -ENOTSUP）
             因此不再有对象。
    T-PTR-2  控制器 AUX 路径：init 参数化、0xA8、config bit1、0xD4 前缀写、bit5 路由
             —— 已完成：`ones_ps2_controller_init(controller, io, targets)`，
             `ones_ps2_take()` 带来源；键盘独占仍走 0xA7，键鼠同主走 0xA8 + 0xF6/0xF4。
             反例：AUX 字节进键盘解析器 / AUX 回复走错通道 → host 断言红
             （`tests/test_ps2_controller.py` 第 4、10 条）。
    T-PTR-3  3 字节 packet 解析：同步位、overflow、符号扩展、按钮
             —— 已完成：`drivers/ps2/src/pointer.c`；
             反例：错位字节、半包、溢出包、空包都不会产生位移（`tests/test_ps2_pointer.py`）。
    T-PTR-4  两路 IRQ 同进程（D-IN-2a）+ 事件 kind + 关闭语义
             —— 已完成：四条 grant leaf 装进同一驱动进程，两个线程各等一路，
             端口锁内读干并按 bit5 分发；事件记录加 `kind` 与指针载荷。
    T-PTR-5  runner 指针注入 + 证据/负例收口
             —— 已完成：`tools/smoke.py --send-mouse "8,0"` →
             `ZERO_QEMU_SEND_MOUSE` → runner 的 QMP `input-send-event`（rel）。
             证据阶梯见 `doc/progress.md` 的 ONS-005-C。

顺序：T-PTR-0 → 1 → 2 → 3 → 4 → 5。1 与 2/3 可并行（不同仓）。4 依赖全部。
T-PTR-1 撤回后顺序变成 0 → 2 → 3 → 4 → 5（已按此执行）。

## 需要维护者确认的点

```text
需要你确认的不是布局，而是：键鼠共主的 authority 形状 + 两路等待形状
推荐：D-IN-1A（两 claim 同进程，Kernel 只保证端口独占）+ D-IN-2a（双线程 + 单一读锁），
      事件记录按 D-IN-3B 加 kind（additive）。
理由：1) 通道独占已由 pio_lease 保证，"同一进程"是组合规则，不需要下沉到 Kernel；
      2) waitset 现在不需要加 IRQ source——dispatcher 等 endpoint，不等 IRQ；
      3) 事件记录现在加 kind 很便宜，等鼠标事件落地再改就是改已发布形状。
替代：D-IN-1B/C 或 D-IN-2b 都会扩大核心，收益是"整齐"而不是新能力。
如果你不反对，我按推荐推 T-PTR-0 起；细节（锁、解析器结构、注入参数）我自行收口。
```

## 不做（理由）

- 不做 B/C 两种 claim 形状：见 D-IN-1 的代价列。
- 不做 waitset IRQ source：见 D-IN-2 的消费者论证。
- 不把鼠标放进 `G-INPUT-1`（键盘）的树里：它是同一控制器的第二个源，会引出 authority 形状问题，
  不与键盘切片混在一起验收。
