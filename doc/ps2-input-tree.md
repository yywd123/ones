# 需求树：与 PS/2 键盘通信（ONS-003-D 的输入子支）

状态：`PROPOSED`（边界待维护者确认：只到"事件到达单一 client"）

上级：ones `PLAN.md` 的 `ONS-003-D`；权威/资源侧由 Zero `G-DEV-1` 子树
`zero:doc/roadmap/legacy-io-multirange-tree.md` 拥有（多段 PIO、端口独占、edge IRQ、PS/2 backend）。
本文件只记录 ones 侧的输入需求、约束、假设与切片，不复制 Zero 的 authority 正文。

为什么这张树在 ones 而不是 Zero：Zero 的树把 PS/2 驱动语义（控制器初始化、扫描码解析、
按键事件）明确列为"不做、归 ones ONS-003-D"。设备 authority 的形状已经由 Zero 的
`legacy-io-multirange-tree` 闭合；本树只消费它。

## G-INPUT-1

用户态的单一 owner 能与 PS/2 键盘通信：按键按下/释放作为有界事件到达被授权的单一 client，
不靠轮询状态端口，也不靠 Kernel 私有测试入口。

## 需求

### R-INPUT-1 控制器端口只有一个 owner

    父：G-INPUT-1
    状态：PROPOSED（Zero 侧已成立，本仓需要 guest 证据）
    方向变更候选：claim 这条授权形状将被"范围 resource grant"取代（`zero:doc/roadmap/kernel-resource-arbitration.md`，
          2026-11-15 方向确认）。需求本身不变——端口只能有一个 owner、不能靠加宽范围取得——
          但实现形状从"claim 持有两段 PIO"变成"同一 resource grant 覆盖 0x60/0x64"。
    验收：一个 claim 同时持有 0x60 与 0x64；第二个 claimer 请求相同端口返回 -EEXIST；
          端口 authority 不能靠加宽范围取得（0x61..0x63 不得进入 authority）。
    证据：Zero `pio_lease_test.c`（host）；本仓待加 guest 负例（T-INPUT-3）。
    未覆盖：鼠标（IRQ12、AUX 通道）。

### R-INPUT-2 按键来自真实中断投递

    父：G-INPUT-1
    状态：PROPOSED（guest 已在 probe 中成立，待迁入产品模块）
    验收：读数据端口的动作排在 IRQ_WAIT 返回之后；投递记录
          `delivery_sequence` 与 `delivery_identity.high` 一致；
          一次投递把输出缓冲读干（否则 edge IRQ 线常高、不再有新边沿）。
    证据：ones `doc/progress.md` ONS-003-F/G 的三级判据（thread-exit / 60 / 65）。
    未覆盖：多事件合并（coalesce）的实际行为。

### R-INPUT-3 事件通道有界，交付失败不永久卡键

    父：G-INPUT-1
    状态：ACTIVE（已实现，证据见下）
    验收：事件通道容量固定（endpoint queue_depth）；发送失败（队列满/客户端不可达）
          时该条事件计入 dropped，并在下一次喂字节前为"客户端以为按着"的键补发
          release（pressed-set 只记成功交付的 press）；client 不会看到永久按下。
    约束：C-INPUT-4、C-INPUT-5
    证据：`tests/test_ps2_keyboard.py`（host：交付失败的 release → 补发 synthesized
          release；交付失败的 press 不留下按下状态；补发失败时键留在表里重试）。
    未覆盖：client 侧消费过慢导致的连续丢事件语义（只保证不卡键，不保证不丢键）。

### R-INPUT-4 撤销与退出不留下 effect

    父：G-INPUT-1
    状态：PROPOSED
    验收：control revoke 后端口租约释放、IRQ 已 mask、receipt 到 `TERMINAL_RELEASED`；
          同一 root 可以重新 claim 同一设备并再次读到按键；driver 进程退出不让
          `PROCESS_WAIT` 卡到超时。
    证据：待建（T-INPUT-3）。
    未覆盖：retire/replacement（Zero P7，仍 `-ENOTSUP`）。

### R-INPUT-5 失败 fail closed，不产生伪造按键

    父：G-INPUT-1
    状态：PROPOSED
    验收：截断序列、非法前缀、命令回复混入、未知键都不得变成"按下"；
          无投递时一个字节都读不到；无 PIO cap 时读取失败而不是返回 0。
    证据：host 解析器测试（已有）+ guest 负例（已有 0x3c/0x41）+ 本仓新增队列负例。
    未覆盖：真机电气层错误（parity/超时）。

### R-INPUT-6 单一 client 通过公开 ABI 收到事件

    父：G-INPUT-1
    状态：PROPOSED
    验收：被授权的 client 阻塞在 `endpoint_receive`，收到 typed record
          （kind / code / flags / 序号 / dropped）；看到期望键的 press+release 后正常退出。
    约束：C-INPUT-2
    证据：`out/smoke-ps2-life*` 的 `main_source=thread-exit`（driver 与 client 都退出 0）；
          同一 client 在 driver 不发事件时超时 0x46（70），构成红/绿对照。
    未覆盖：多 client、焦点、按键布局、快捷键（见 N-INPUT-2）。

### R-INPUT-7 事件源消失对客户端可见

    父：G-INPUT-1
    状态：PROPOSED
    验收：驱动退出后发送侧关闭，客户端从 `endpoint_receive` 得到关闭结果，并在此前提
          （press+release 已收齐）下正常收尾；关闭前队列里的剩余事件仍被取完。
          不允许只靠客户端自己的 deadline 超时结束。
    约束：C-INPUT-2
    证据：正向 `out/smoke-ps2-close/`（`main_source=thread-exit`）；把 root 的
          `SHUTDOWN_SEND` 去掉后同一 goal 变 `main_status=0x4b`（75，"事件到齐但通道没关"），
          构成红/绿对照。
    未覆盖：驱动异常终止（非正常退出）时的关闭；多 client 下谁观察关闭。

## 约束

- `C-INPUT-1` Kernel 不实现 PS/2 驱动语义：控制器初始化、扫描码解析、事件状态都在 ones。
  Kernel 只保留端口独占、IRQ route/mask/delivery 和 receipt 状态机。
- `C-INPUT-2` 事件只走公开 ABI（`PIO_READ/WRITE`、`IRQ_ARM/WAIT/DELIVERY_READ/ACK`、
  `endpoint_send/receive`）；`SYSCALL_DEBUG_WRITE`、dump、私有符号不得作为数据通道。
- `C-INPUT-3` 设备身份不从端口范围派生；端口只是 resources。
  ~~实现形状：固件 HID/UID + `PROVIDER_ATTESTED`~~ —— 该形状已作废（2026-11-15）：身份来自
  驱动对设备的探测与它向 `registry` 的报告，固件 HID 只是其中一个输入，内核不再持有设备身份
  （`zero:doc/roadmap/kernel-resource-arbitration.md`）。
- `C-INPUT-4` 驱动不在中断/投递路径上做无界工作：每次投递的读字节数、每次唤醒的
  事件数都有上限。
- `C-INPUT-5` 队列溢出不能靠"client 永远来得及时"来避免；溢出路径必须在 host 测试里可构造。
- `C-INPUT-6` 不为了本需求扩 ABI：Zero 侧已有的 claim/IRQ/receipt 形状足够。

## 假设与失效条件

- `A-INPUT-1` QEMU q35 的 PNP0303 形状稳定（0x60/0x64/IRQ1 edge/high）。
  失效条件：QEMU 版本或 machine type 变化 → 重新跑发现断言，不修改断言去迁就。
- `A-INPUT-2` QMP `send-key` 是合法的输入刺激（一次按键 = make + break 多个字节）。
  失效条件：换真机或 QEMU 行为变化 → 需要新的注入通道；不得用"伪造扫描码直接喂解析器"
  冒充被测路径。
- `A-INPUT-3` 单一 client 足够表达"能通信"。
  失效条件：出现第二个真实消费者（显示服务要焦点、Doom 要输入）→ 进入 `ONS-003-E` dispatcher。
- `A-INPUT-4` 键盘 owner 是单一的长期进程；它退出即代表设备回到未授权状态。
  失效条件：引入可重启的 service supervisor → 需要重启语义（现由 root 组合保证）。

## 非目标

- `N-INPUT-1` 鼠标（`ONS-005`）。它是同一控制器的第二个源，会引出"一个 claim 只能持一个
  IRQ"、AUX 通道与多路等待的形状问题；不在本树内顺手做。
- `N-INPUT-2` 输入 dispatcher、焦点、按键布局、快捷键、文本输入（`ONS-003-E`）。
- `N-INPUT-3` typematic 自动重复、scan set 1/translation 支持、热插拔与端口重扫、retire/replacement。
- `N-INPUT-4` 真机验证。本项目证据只覆盖 QEMU。

## 候选与决策

### D-INPUT-1 事件出口

    思想：单一 client 通过 endpoint 收 typed record；有界队列就是 endpoint 的
    queue_depth，驱动不再另建 ring（多一层队列只会多一份丢事件的解释）。
    上游消费：公开 endpoint send/receive ABI；claim 安装的 PIO/IRQ caps；client 的 endpoint cap。
    下游要求：client 必须处理"队列空"（阻塞/超时）与"溢出"（事件里带 dropped 计数），
              不能用"收到事件就代表没丢"来推断状态。
    依赖/上限：endpoint 单 client；ring 容量固定；单次投递事件数有界。
    失败语义：endpoint 关闭 → 驱动丢弃事件但继续维护 pressed-set；不因为 client 消失而卡死设备线程。
    代价：一个 ring、一个事件 record、一条 endpoint 通道。
    撤回条件：出现 dispatcher 后，若它要求共享内存 ring 或可等待队列，本 D 被取代而不是叠加。

### D-INPUT-2 溢出策略

    思想：发送失败即丢该条 + pressed-set 合成 release（没有可 drop-oldest 的本地
    ring；边界在 endpoint 队列）。
    上游消费：解析器给出的按/放状态。
    下游要求：client 看到 dropped 计数；合成 release 与真实 release 用同一 record 形状。
    失败语义：溢出只丢事件、不丢状态；pressed-set 始终反映"client 认为按着哪些键"。
    代价：pressed-set（最多几十个键位）+ 合成路径。
    撤回条件：若将来证明"阻塞设备线程"可接受（不会拖死无关路径），可简化；当前认为不可接受。

### D-INPUT-3 撤销后的设备状态

    思想：`control revoke` 只收回端口/IRQ authority 与 receipt；控制器寄存器状态由 driver 负责，
    下一个 owner 必须做完整 init（当前的 controller init 已是完整序列）。
    上游消费：Zero backend `quiesce` 现状（PS/2 是 no-op）与 `pio_lease_release_owner`。
    下游要求：任何新的 PS/2 owner（如鼠标）都不得假设"设备已被上一个 owner 复位"。
    失败语义：driver 崩溃未 quiesce → 控制器继续扫描、IRQ 被 mask、端口已释放；
    下一个 owner 全量 init 即可，不依赖上一位的清理。
    撤回条件：若 Kernel 改为强制 quiesce（需要 Kernel 懂 PS/2 语义，违反 C-INPUT-1），本 D 作废。
    备注：这条与 Zero 的 backend 契约是同一事实，必须同步写进 Zero 的 implementation 文档，
          否则两仓各有一份解释。

## 切片

### T-INPUT-0 先红：事件到不了第二个进程

    满足：R-INPUT-6（红证人）
    改动：新建最小 client 进程，阻塞 `endpoint_receive`；按键后断言收到事件。
    证据：当前必然超时（驱动还不发事件）→ 记下这个失败作为基线。
    反例：把"驱动内部打印"当成事件到达（C-INPUT-2 禁止）。
    未覆盖：不验证任何设备行为，只固定"通信缺失"这个事实。

### T-INPUT-1 驱动模块化与有界队列（R-INPUT-2/R-INPUT-3）

    改动：`drivers/ps2/src/` 增加 event queue 与键盘上游客（controller 保持端口/IRQ 归属）；
          probe 里的读干、ACK、解析编排迁入模块；`tests/` 只留编排。
    证据：host 覆盖溢出→合成 release、截断序列、回复字节不得进解析器；guest 仍 thread-exit。
    反例：溢出后 client 看到某键永久按下；一次投递无限读字节。
    未覆盖：多 client。

### T-INPUT-2 单一 client 收事件（R-INPUT-6）

    改动：驱动把事件 `endpoint_send` 给 client；client 收到 press/release 与 Esc 后退出。
    证据：guest 断言 client 收到的事件序列；QMP journal 记录注入。
    反例：未授权进程拿到事件；client 退出后驱动卡死；事件重复投递同一条。
    未覆盖：焦点/路由/布局（N-INPUT-2）。

### T-INPUT-3 生命周期与独占（R-INPUT-1/R-INPUT-4）

    改动：guest 负例——第二 claimer 抢 0x60 得 `-EEXIST`；revoke 后重新 claim 成功并再读到按键。
    证据：`main_status` 对应断言号；receipt 到 `TERMINAL_RELEASED`。
    反例：漏 `pio_lease_release_owner` → 第二次 claim 红；revoke 后 IRQ 仍可投递。
    未覆盖：内核强制 quiesce（D-INPUT-3 已决定不做）。

### T-INPUT-4 负例矩阵收口（R-INPUT-5）

    改动：把 host-only 与 guest 的负例列成一张表，标注哪些只能 host 证明。
    证据：每条都指向具体断言/状态码/证据目录。
    反例：把 host-only 的错位序列写成 guest 已证明。
    未覆盖：真机电气层。

### T-INPUT-5 收口

    改动：`doc/progress.md` 证据、`PLAN.md` ONS-003-D 状态、Zero `current_todo` 链接；
          与本树同步更新。
    证据：命令 + identity + 判据。
    未覆盖：无。

## 实现事实（2026-11-14）

    T-INPUT-0  红证人：client 阻塞 receive，driver 不发事件 → 0x46（70）
    T-INPUT-1  drivers/ps2/src/keyboard.{h,c}：事件记录、pressed-set、补发路径；
               host 覆盖交付失败/补发/未知键（`tests/test_ps2_keyboard.py`）。
               驱动进程本体在 drivers/ps2/src/driver.{h,c}：boot 结构、初始化、
               ARM/WAIT、读干缓冲、ACK 都在模块内，由 client sink/stop 决定何时收尾；
               probe 的 child 只剩"把 boot 交给驱动 + 事件出口"。PIO→控制器适配层
               从 runtime/ 移入 drivers/ps2/（PS/2 专用胶水不该占通用运行时）。
    T-INPUT-2  probe 建 endpoint，给 driver 派生 SEND、给 client 派生 RECEIVE；
               driver 每次投递读干缓冲并把事件 inline 送出；client 断言
               press+release → thread-exit（2/2）
    T-INPUT-3  生命周期：claim #1 持端口时第二个 claim 的 commit 得 -EEXIST；
               revoke → RELEASED 后重新 claim → COMMITTED → revoke → RELEASED
    T-INPUT-4  负例：不注入 0x3c（60，无投递）、注入 b 0x41（65，有投递无期望键）；
               host-only：错位/截断/交付失败，QEMU 不给注原始字节
    T-INPUT-5  本文件 + `doc/progress.md` + `PLAN.md` + Zero `current_todo`

实测确认的两条 Kernel 行为（细节归 Zero 的 owner 文档，本树只链接）：

    · claim 生命周期绑在 target process 上：driver 进程一退出，端口租约与 IRQ 就被收回。
      所以"第二个 claimer 抢端口"的负例必须在 driver 还活着（或还没启动）时做。
    · 复用一个失败提案的 request identity 再 propose 会得 -EEXIST；重试用新 identity。

## 顺序

    T-INPUT-0 → T-INPUT-1 → T-INPUT-2 → T-INPUT-3 → T-INPUT-4 → T-INPUT-5（全部完成）

T-INPUT-1 不依赖 T-INPUT-2；T-INPUT-3 需要 T-INPUT-1 的模块形状；T-INPUT-4 收的是前三条的负例。

## 依赖

```text
上游（已成立，不需要本 goal 新增）：
  Zero G-DEV-1：FIRMWARE_DEVICE locator、claim backend（PS2_KEYBOARD）、pio_lease 独占、
                edge IRQ route、IRQ ARM/WAIT/DELIVERY_READ/ACK、receipt 状态机
  Zero G-USER-1：ones 的 construction/runtime、ABI snapshot 导出
  Zero G-CAP-1/G-IPC-1：capability 安装、endpoint send/receive

下游：
  本仓 client（测试应用）→ 将来的 dispatcher（ONS-003-E）
  ONS-004 Doom 的键盘输入（等本树完成）

不依赖：
  Zero P7（retire/replace）
  鼠标 ONS-005
  input dispatcher ONS-003-E
```

## 需要维护者确认的点

```text
需要你确认的不是布局，而是：本 goal 的边界
推荐：到"事件经 endpoint 到达单一 client"为止，包含驱动有界队列与 revoke/reclaim 生命周期；
      不含鼠标、dispatcher/焦点、真机。
理由：1) "能通信"必须有仓外消费者，否则只是驱动内部自测；
      2) dispatcher 是焦点/路由策略域，没有第二个消费者前建设它就是为假想需求扩机制；
      3) 鼠标会引出"一个 claim 只能持一个 IRQ"与多路等待的形状问题，属于 ONS-005 的授权点。
替代：只做到"驱动内部队列 + guest 断言"（更小，但等于没证明通信）。
如果你不反对，我按推荐继续；布局细节我自行收口。
```

另有一条 authority 契约需要你点一下（不是布局）：`D-INPUT-3` 的撤销语义 ——
`revoke` 只收回 authority、设备寄存器状态由下一个 owner 全量 init。这条要同步写进 Zero 的
device backend 契约，否则两仓会有两份解释。

## 不做（理由）

- 不做鼠标：见 `N-INPUT-1`。它需要新的 class/instance 与 IRQ12 backend，还要先定
  "一个 claim 一个 IRQ"下的键鼠同主形状，属于独立授权点。
- 不做 dispatcher：见 `N-INPUT-2`。焦点与路由是显示/桌面策略，`ONS-003-E` 的消费者尚未出现。
- 不为本 goal 扩 Kernel ABI：见 `C-INPUT-6`。claim/IRQ/receipt 的形状已经够用，
  扩它就是拿"以后可能要用"当理由。
