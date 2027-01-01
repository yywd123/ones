# 首轮推进证据与接线缺口

本文记录本轮直接观测与源码调查；任务顺序仍由`../PLAN.md`拥有。没有commit或push，没有改Zero。

## 已执行的窄切片

`ONS-002-B`部分完成：`tests/process_probe/src/child.c`独立编译/link/objcopy，派生`child.bin`与build目录中的`child_image.h`；父程序只把此测试成员装入新memory object，再经public construction建立process、map code/stack、create/start thread、WAIT读取状态。没有新bundle成员schema、Kernel专用入口或私有头。该打包只适用于测试证人，不是正式应用安装协议。

父进程顺序启动两个独立子进程，分别要求公开WAIT返回正常退出状态0和7；校验record size/version、reason、process/winning-thread identity以及audit cookie。代码seal和map复用现有契约。成功后close各handle；不把WAIT/close解释为join或最终净页回收。失败尝试terminate直接child及有界WAIT，最终root process-exit保留断言号；不声称子树清理保证。

实际运行：

- `out/child-wait-smoke/`：GCC消费者，runner exit 0，诊断为root thread-exit。
- `out/child-wait-clang-smoke/`：Clang消费者，runner exit 0，同样root thread-exit。
- `out/child-wait-bad-smoke/`：错误预期fixture，runner exit 1；`dump-diagnostic.json`显示process-exit status `000000000000006d`，对应父程序断言109（WAIT status不等于预期），不是panic或timeout。

共同Kernel输入为`../zero/output/scaffold-results/debug/20261010T161229.175085Z-debug-93561/build-inputs`，TCG/SMP1/q35/Intel IOMMU deny-all/OVMF。各run的manifest记录实际EFI、bundle、runner与firmware摘要。此Kernel产物是历史输入，不追认成当前Zero HEAD的构建验证。GCC/Clang只指ones消费者，不代表双compiler Kernel matrix。

重要限制：root terminal dump是诊断及完成类别事实，不是用户态ABI semantic-result oracle；目前缺独立public completion通道。上述运行证明路径得到支持性证据，不能把`ONS-002-B`完整门禁写成PASS；也未验证USER_FAULT子进程、最终回收、跨进程IPC或服务关闭。`tools/smoke.py`仍是启动smoke，不是业务结果裁判。

复跑（在ones根目录；evidence输出目录必须新建且不得存在）：

    python3 tools/export_abi.py --zero ../zero --consumer process --output out/abi-process
    python3 tools/build.py --abi out/abi-process --packer ../zero/scripts/pack-root-bundle.py --program child-wait --output out/child-wait
    python3 tools/smoke.py --zero ../zero --kernel ../zero/output/scaffold-results/debug/20261010T161229.175085Z-debug-93561/build-inputs --firmware /usr/share/ovmf/OVMF.fd --build out/child-wait --output out/new-child-smoke

已有snapshot应复用，不能覆盖；Clang使用`--cc clang`；反向fixture使用`--bad-expectation`及独立output。反向runner非零本身不是充分证据，必须核对具体断言。

`ONS-003-D`部分完成：`drivers/ps2/src/decode.c`私有Set 2字节解析，支持第一消费者的WASD、空格、Enter、Esc、方向键；make/break、E0、非法重复prefix、未知字节及Pause有界丢弃在host测试中运行。它没有PIO/IRQ、controller事务或按键状态owner，不能叫完整键盘driver。controller必须先证明关闭translation及scan set，分离回复字节；丢字节/超时/parity错误后reset。Pause截断后若不reset可能吞后续数据，不能把有界丢弃称为自同步恢复。

    python3 -m unittest discover -s tests -v

## ONS-002-A：公开接线调查（源码证据）

### ONS-002-C新增IPC窄证人

`--consumer ipc`导出额外公开endpoint头，`--program ipc-probe`构建独立父/子测试成员。父程序创建两条深度1的endpoint队列，将receive-only请求handle和send-only回复handle派生到child，启动后发送带既有transaction_tag/opcode字段的私有测试消息。子程序验证请求并回复opcode+1、关闭自己的handle，然后process-exit；父程序验证回复和公开WAIT记录，再显式shutdown/close endpoint。未引入ones正式服务协议、shared buffer或Kernel ABI。

实际证据：

- `out/ipc-aligned-gcc-smoke/`：GCC消费者，runner exit 0。
- `out/ipc-aligned-clang-smoke/`：Clang消费者，runner exit 0。
- `out/ipc-aligned-bad-smoke/`：故意改错回复预期，runner exit 1；诊断process-exit断言115（`0000000000000073`），不是timeout/panic。
- `out/ipc-verification.json`保存GCC及负例的实际命令、退出码、输出；各smoke manifest绑定实际产物。
- `python3 -m unittest discover -s tests -v`：5项通过；PS/2测试分别用GCC/Clang及UBSan执行，增加全部256个首字节后reset恢复证人。

发现并修复child入口对齐：原本thread直接进入C函数，Clang生成movaps时不满足SysV函数入口栈对齐，guest触发父程序断言114。只增加`tests/process_probe/src/start.S`对齐后call C函数、同步entry与构建，Clang同一路径变绿。旧失败证据在`out/ipc-probe-clang-smoke/`，旧反汇编可由其child.elf复查；不以关优化或禁用SSE掩盖问题。

复跑：先用新目录导出`--consumer ipc`快照；build指定`--program ipc-probe`，可加`--cc clang`或`--bad-expectation`；smoke使用相同显式Kernel输入与新的证据目录。

仍是部分完成：root dump只用于诊断，不是public ABI semantic oracle；IPC、无权请求、peer death及带WAIT的receive关闭返回已有窄证人，waiter登记后唤醒已另行补上（见下节），仍无正式runtime封装。失败清理仍只尝试直接child，未承诺资源预算恢复，不声称完整ONS-002-C PASS。

### ONS-002-C：waiter 登记 → 唤醒的分离证人

原缺口是"没有先观察到登记就断言被唤醒"，那无法区分"真的睡过"与"发送和接收恰好撞上"。
`endpoint_inspect` 公开描述符里已有 `receive_waiter_count`，不需要新机制：

- 父进程启动 child 后**先轮询 inspect 直到 `receive_waiter_count == 1`**（每次让出 CPU，
  SMP1 下 child 才可能先跑到 RECEIVE），此时才 SEND；收到回复后再要求该计数回到 0。
- 构建开关：`--waiter-probe`（正例）、`--bad-waiter-probe`（唤醒后仍要求 1）、
  `--bad-registration-probe`（刚观察到 1 却要求 0）。

实际证据（Kernel 输入 = Zero `20261205T150305.270200Z-debug-1923677` 的 `build-inputs`）：

- `out/ipc-waiter-smoke/`：runner exit 0，`main_source=thread-exit`——登记被观察到、
  回复正确、计数已摘除。
- `out/ipc-waiter-bad-smoke/`：runner exit 1，`process-exit status 0x79`（断言 121）。
- `out/ipc-waiter-badreg-smoke/`：runner exit 1，`process-exit status 0x7a`（断言 122），
  证明登记那次观察确实读到了 1，而不是跳过了检查。

三个断言各自红过一次，才可以说"阻塞后唤醒"成立；它仍不等于 join、最终回收或 public completion。


- bootstrap类型：Zero `include/zero/experimental/construction.h:185`；root domain及bundle范围显式交付，不猜slot编号。Kernel producer在`src/kernel/production_init.c:136`；入口参数由thread bootstrap交付。
- process/thread/map接口：`construction.h`的descriptor与syscall区域；已有真实public消费者`user/integration/root_bundle/tail_launch.c:91-198`证明可追踪的调用形状。ones独立编写窄证人，没有迁移其supervisor策略。
- WAIT：`include/zero/experimental/wait.h:111-139`是公开exit record和descriptor；本轮父程序直接验证其字段，不消费私有dump里的子进程布局。
- bundle多member：`scripts/pack-root-bundle.py:38,75,110`支持opaque tail但不解释用户态成员；正式成员目录、验证和launch policy不是现成的ones契约。本轮测试仅嵌入独立编译child，不冒称完成正式多member安装。
- IPC窄证人已有guest witness，但不能把它扩写为正式服务runtime、public completion或最终资源回收保证。

## ONS-003-A：硬件路径缺口（源码证据）

PCI catalog目前不是BAR authority：`src/kernel/device_graph/catalog.c:13-58`从PCI fact投影vendor/device/class/subclass/prog-if摘要，没有Bochs BAR资源publication。`src/arch/x86_64/main.c:186-209`stage graph摘要，另发布COM2专用profile。`src/kernel/device/catalog_bootstrap.c:102-127`只允许authorized root打开catalog，一次交付后消费bootstrap引用。

因此公开MMIO syscall存在不代表Bochs能claim。下一步需要明确BAR事实与可claim资源如何由唯一owner登记、绑定occupant identity、验证范围/属性及撤销；不能在ones硬编码物理地址，不能复制COM2 profile给任意PCI设备。

PS/2当前未找到公开专用资源接线：交叉盘点`src/`、`include/`和`doc/`后，生产代码仍没有`PNP0303`、`PNP0F13`、`i8042`或controller publication；命中仅为third-party uACPI宏和roadmap原则。该结果不能断言硬件不存在，只能证明目前已查链路没有向ones交付controller端口/IRQ资源；缺口不是键盘字节parser不够。

QEMU Bochs规格参考：https://www.qemu.org/docs/master/specs/standard-vga.html 。PCI `1234:1111`，BAR0 framebuffer，BAR2寄存器MMIO；不假设固定framebuffer地址。

## ONS-007：uACPI迁移不是新方向

Zero `doc/roadmap/device-graph.md:215-248`为CONFIRMED：完整uACPI、AML、namespace、GPE/Notify进入独立`firmware_service`，Kernel只保留不可绕过的table事实验证、受限broker与interrupt机制。

实际仍在Kernel：`src/arch/x86_64/acpi/acpi.c:466,472`调用uACPI initialize/namespace load；`device_graph/firmware.c`消费Kernel产生的firmware/PCI关系。不能把这些私有事实视为ones已获授权。

路线已确定，细节尚非自动批准。先盘点immutable table snapshot、typed boot事实、OpRegion broker、SCI/GPE event和Kernel消费者的依赖；拟议第一迁移切片为只读table输入与用户态namespace初始化的可验证路径，真实AML的OpRegion访问未获授权时必须拒绝。不要为了迁移先授予任意physical/PIO/PCI config authority，也不要把整个AML interpreter放入device_manager。

本轮将`ONS-007-A`源码盘点收口到`doc/firmware-service-audit.md`：确认`main.c`中的启动调用链、Kernel OSL的table/SystemMemory映射、PCIConfig/SystemIO broker、SCI handler和未实现的deferred work入口，并形成只读immutable table snapshot候选。该候选仍未确认；snapshot schema、broker syscall、worker/SCI ACK及service crash语义继续保持待决，不实现userspace uACPI。

## ONS-004-A：Doom初查（未导入）

候选`ozkl/doomgeneric`，`git ls-remote`实测master commit `dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284`。GitHub API metadata请求403 rate-limit，改用git refs查询成功。前期raw/master文本仅作调查，未作为固定快照输入，也未复制源码进ones。

平台入口包括DG_Init、DG_DrawFrame、DG_SleepMs、DG_GetTicksMs、DG_GetKey、DG_SetWindowTitle；默认像素路径为uint32_t，另有CMAP256分支。真实WAD后端依赖fopen/fclose/fseek/fread和分配；只接画帧钩子不足以运行。

许可证文本是GPLv2，WAD后端文件声明GPLv2-or-later；这不是one-license覆盖全树审计。Zero禁止复制/近似改写GPL实现，因此正式移植须先确认独立第三方应用的来源、分发/链接/许可边界，不能把调查源码改写进ones runtime。WAD尚未选择，不导入商业资源。

来源：https://github.com/ozkl/doomgeneric ，raw的`doomgeneric/doomgeneric.h`、`doomgeneric/w_file_stdc.c`与`LICENSE`。

本轮将调查收口到`doc/doom-dependency-audit.md`：固定ref为`dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284`，逐项记录平台钩子、启动顺序、stdio WAD后端、GPLv2边界和未决的源码/WAD identity。实际重新读取固定ref的四个raw URL；没有下载、导入或修改第三方源码，也没有导入WAD。因此`ONS-004-A`仍未完成，待维护者确认许可/分发边界及合法WAD来源。

## 独立审查处置

### ONS-002-C本轮继续推进：无权请求与权限放大反证

在不新增Kernel ABI或测试后门的前提下，补了一个真实跨进程capability权限证人：

- 正常child只持有request endpoint的`RECEIVE | CLOSE`，先尝试`SEND`，必须得到`-SYSCALL_EPERM`，然后才消费请求并向reply endpoint发送回复。
- `--bad-rights`构建变体故意向child授予`SEND`；child会以状态`204`退出。父端的非阻塞WAIT必须观察到这个错误结果并以状态`117`失败，不能把它混成timeout或reply错误。
- 正常构建：`out/ipc-probe-next/`；正常QEMU证据：`out/ipc-probe-next-smoke/`，runner exit 0。
- 权限放大坏例：`out/ipc-probe-bad-rights/`；QEMU runner exit 1，解码`out/ipc-probe-bad-rights-smoke/receipt/serial.log`得到`main_status=0x75`（117），`main_source=process-exit`、`reason=root-main-thread-exit`。这证明命中了用户态断言，但仍不是public completion。

该证人覆盖“无权请求被拒绝”和“错误权利使反证变红”，不证明capability authority的完整生命周期、peer-death处理或最终资源回收。

### ONS-003-A：设备接线调查继续收口

本轮没有硬编码设备地址或新增Kernel authority，只核对Zero当前公开面与实现路径：

- `zero/experimental/device.h`已经公开Catalog scan、view/proposal/receipt/claim、PIO、MMIO和IRQ接口；其中Bochs VGA class identity为`QEMU_BOCHS_VGA`，PCI属性记录可表达vendor/device/class，资源记录可表达MMIO/PIO/IRQ及generation。
- syscall dispatcher确实把`CATALOG_OPEN`、`MMIO_MAP`、`PIO_READ/WRITE`和IRQ操作接到Kernel实现；这证明入口存在，不证明ones root已经获得catalog handle、设备claim或具体资源安装。
- `device-graph.md`的已确认边界要求PCI trusted scanner只发布安全事实，userspace负责匹配/选择；claim必须绑定精确identity、generation、resource和安全组，不能从`1234:1111`或扫描记录自行铸造authority。
- 显示首个可实现切片仍需一个真实root可观察证人：catalog打开结果、扫描到Bochs实体、view resource记录、proposal/receipt提交与commit、安装到ones进程的MMIO mapping，以及失败时的撤销终态。当前ones没有这个consumer和证据链，因此本轮不实现Bochs寄存器或固定framebuffer地址。
- 进一步追到真实启动路径：`production_init.c`在root thread启动前调用`device_catalog_bootstrap_init(process)`，随后`device_catalog_bootstrap_open(process)`只允许这个production process成功、只交付一次catalog capability；因此设备接线不是“Kernel没有交付入口”，而是ones尚未消费这条一次性交付接口。集成测试`src/integration/tests/device.c`已有scan/view/claim的Kernel侧调用形状，但它不是ones用户态证据。

调查结论：`ONS-003-A`仍尚未完成，但阻塞点已收窄到ones consumer：需要导出`device.h`、让root实际调用catalog-open/scan/view，并在同一真实路径上记录claim和失败回收。不能直接复制Kernel集成测试或把它当用户态证据。PS/2端口与IRQ同样不能由现有头文件推断已授权。

### ONS-003-A窄consumer：catalog/view只读路径

已新增`tests/device_probe/src/main.c`，只使用显式`device.h`、`execution.h`和`capability.h`，不调用claim、PIO、MMIO或IRQ：root打开一次catalog，创建scan，逐个取得view，按带padding的record span读取并校验header，关闭view/scan/catalog。Bochs class只作“至多一个”的一致性检查；当前环境没有把缺少Bochs实体伪装成成功条件。

- ABI快照：`out/abi-device/`，由`tools/export_abi.py --consumer device`生成。
- 构建产物：`out/device-probe/`，`program=device-probe`。
- QEMU证据：`out/device-probe-smoke/`，GCC Debug / QEMU TCG / SMP1；runner exit 0，说明root实际消费catalog/scan/view并正常关闭公开handles后THREAD_EXIT。
- 早期证人曾错误地把`header.size`与返回span直接比较，QEMU命中用户态105；按Zero实现的`align_up(header.size, 8)`修正后重新构建并跑通。这只证明record framing读取，不证明Bochs资源或claim authority。
- 当前probe又校验每个view恰有一个summary、summary的`generation/identity`非空、每个resource record与summary的identity/generation一致，且resource数量等于summary声明；加入这些不变量后重新构建和QEMU smoke仍通过。
- 追查严格Bochs探测未命中的根因：Zero源码中`QEMU_BOCHS_VGA` class identity目前只被integration `device.c`作为期望值引用，未找到production PCI/catalog publication将该class绑定到实际PCI function；x86启动路径明确发布的是ACPI device graph和COM2 profile。故不能把“QEMU存在标准VGA”推断成当前Catalog已有可claim的Bochs实体，这个缺口属于Zero publication/设备事实接线，不由ones私自补齐。
- 继续追到更窄的跨仓缺口：`src/kernel/device_graph/catalog.c`当前把每个PCI entity发布成`PCI_SUMMARY` class，只发布vendor/device/class/subclass/prog-if五个property，且没有填充MMIO/PIO/IRQ resource record；因此即使ones识别到`1234:1111`，仍没有可供proposal请求的资源key、generation-bound resource或claim输入。要实现Bochs backend，Zero侧至少需要经治理确认的PCI资源publication与Bochs分类策略，不能在ones把PCI property解释成硬件authority。

`deleg_279d81db`为只读fresh-context review，其报告针对早期路径与产物；之后目录迁移及IPC变更不自动继承完整复审结论。

- completion缺口：`DUPLICATE`，保留DEC-001及ONS-002-B/C部分完成状态。绕过guest断言直接thread-exit仍可能通过启动smoke，所以dump不得提升为ABI verdict。
- child TU include闭包漏检：`ACCEPTED`，审查返回前已将child.o/child-start.o纳入(source,object)审计；新增child-only私有头拒绝证人，并在临时clone中移除child.o审计确认该输入会被放行。只说明定向修复，不提升为全工具安全证明。
- 未登记snapshot头可使用：`ACCEPTED`，实际依赖的snapshot头集合必须是manifest headers的子集；已登记头仍按摘要校验。新增删除execution.h登记但保留并改动文件的拒绝测试；禁用集合检查实测该测试变红，恢复后通过。
- 非零正常退出不等于USER_FAULT/TERMINATED：`ACCEPTED`，本轮只验证NORMAL的0/7，不称异常退出覆盖。
- 失败清理仅best-effort：`ACCEPTED`，terminate/WAIT返回值不用于宣称成功，不证明最终回收；后续正式runtime须单独明确失败路径。

复跑`python3 -m unittest discover -s tests -v`；最新总数以实际运行日志为准，早期5项记录保留为历史证据。未执行修复后的fresh-context复审；IPC与硬件整体仍未闭合。

## 待确认清单

- `DEC-001`：ones用户态public completion承载与parser owner；它要与Kernel diagnostic dump语义分离，复用transport不等于复用oracle。倾向复用既有公开通信机制交付有界typed结果，而非新增Kernel测试后门。
- `DEC-002`：Bochs BAR资源authority接线及PS/2资源发现；先形成Zero候选和独立review，不复制专用fixture的authority。
- `DEC-003`：display buffer提交/复用/退出协议与input overflow恢复；此轮不实现未经确认的共享生命周期。

### `DEC-006`：PCI resource publication → Bochs claim（独立待决任务）

要解决的矛盾：PCI scanner已经拥有硬件观察事实，但当前Catalog只给userspace一份PCI属性投影；Bochs driver需要BAR范围、cache policy、generation和可撤销claim，不能从vendor/device property自行推导。直接把BAR暴露出去最短，却会把观察事实误变成authority；继续只给summary则ones永远无法合法建立MMIO effect。

候选方向：

- 最小收口：PCI graph adapter在发布实体时附带经过Kernel验证的typed resource facts（BAR、PIO/IRQ如适用、resource epoch和安全组），Catalog仍只投影事实；userspace以精确identity/generation/resource key提交profile，Kernel proposal重新验证范围、隔离和撤销。代价是要冻结resource record字段、BAR cache policy、共享/不可claim语义和PCI removal/revalidation失败结果。
- 临时专用接线：只为Bochs建立一个PCI-specific publication/backend，把`1234:1111`映射成固定profile。代价是会复制PCI/Bochs authority判断，绕过device graph的通用资源事实，且未来换显示设备必须再造一套；不建议采用。
- 继续只读调查：ones先消费PCI property并记录“找到候选但无resource”，不创建claim。代价是不能推进显示效果，但不会制造未确认的硬件authority；这是当前默认路径。

建议保留第一方向作为Zero侧`PROPOSED`候选，未获确认前执行第三方向。必须先红的证人：resource key/generation不匹配、BAR范围外请求、非claimable/shared resource、设备移除后的旧view/旧proposal，均应在Kernel proposal或MMIO map阶段具体拒绝；不能用ones property parser通过代替。验收需要同一QEMU产物下的catalog record、合法claim/MMIO、每类拒绝和revoke terminal证据，并由Zero fresh context审查ownership与失败清理。
- `DEC-004`：独立Doom应用依赖和合法WAD来源；此轮未下载/导入第三方依赖。
- `DEC-005`：firmware_service迁移的第一个精确接口切片；高层职责已确认，当前待定的是受限交付及失败语义，不重新争论应不应该迁移。

`ONS-003-D` controller authority再做一次交叉盘点：Zero `src/`与`include/`中没有生产`i8042`、`PNP0303`、`PNP0F13`或PS/2 controller接线；命中仅为third-party uACPI的`ACPI_IA_PC_8042`宏和roadmap中关于legacy port I/O的原则说明。该零结果不能证明硬件不存在，只能证明当前已查源码没有向ones交付controller port/IRQ authority；因此仍停在host parser子集。

### `DEC-001` public completion审计

新增`doc/public-completion-audit.md`，只记录现有路径、候选方向和必须先红的证人，不实现新契约。endpoint仅可作guest内部候选，当前缺获授权输出消费者及guest→host桥，host不能凭guest handle读取endpoint。先调查完整输出链，再确认record schema、提交/重复/缺失/死亡语义及runner verdict owner。现有WAIT、endpoint reply和Kernel terminal dump均不自动升级为正式public completion。

### `ONS-002-C`窄证人：endpoint owner-death / peer-death

新增`--peer-death`构建变体，仅消费Zero已有公开endpoint的`lifetime_owner_process`、`INSPECT`和生命周期字段，不新增ABI或Kernel测试入口。父进程把两个endpoint绑定到新建child作为lifetime owner；child完成请求/回复并正常退出；父进程随后通过公开`ENDPOINT_INSPECT`验证reply endpoint进入`DEAD`，同时具备`SEND_CLOSED`、`RECEIVE_CLOSED`、`OWNER_DEATH_TRIGGERED`且队列为空。该证人把“child退出触发endpoint关闭”与WAIT终态分开观察。

实际证据：

- `out/ipc-peer-death-3/manifest.json`与`out/ipc-peer-death-clang-2/manifest.json`：分别为GCC/Clang、`program=ipc-probe`、`peer_death=true`，记录`root.bnd`摘要及parent源码摘要。
- `out/ipc-peer-death-3-smoke/`与`out/ipc-peer-death-clang-2-smoke/`：QEMU TCG/SMP1均runner exit 0；两份`dump.json`均为`root-main-thread-exit`、`main_source=thread-exit`、无root failure status。
- 首次变体曾因遗漏`PROCESS_RIGHT_BIND_LIFETIME`命中用户态状态111；补齐该真实前置权限后重新构建并通过。该失败是权限配置证人，不计入成功路径。
- 反向变体`out/ipc-peer-death-bad-smoke/`故意把生命周期预期改为`LIVE`，runner返回1；`receipt/serial.log`明确记录`main_source=process-exit`、`main_status=0x76`（断言118），不是timeout/panic。这证明新增owner-death断言本身能被错误预期击穿。
- 初版peer-death在Clang下曾因父进程与owner-death关闭reply endpoint存在竞态命中断言114；当前peer-death变体只用普通IPC发送启动child，然后等待owner退出并检查endpoint terminal state，正常IPC的reply检查仍由非peer-death变体覆盖。这样没有把调度偶然性当作生命周期证据。
- waiter变体`out/ipc-peer-waiter-2-smoke/`让父进程在reply endpoint上调用带WAIT及deadline的receive，返回`-SYSCALL_EOBJCLOSED`；QEMU TCG/SMP1 runner exit 0。child立即退出，未先观察waiter登记，因此不排除receive进入时endpoint已经关闭，不能证明阻塞后唤醒。反向变体`out/ipc-peer-waiter-bad-smoke/`把预期改成`-SYSCALL_EAGAIN`，runner返回1且`main_status=0x77`（断言119），只证明返回值检查能被错误预期击穿。
- Clang waiter复跑：`out/ipc-peer-waiter-clang/`与`out/ipc-peer-waiter-clang-smoke/`构建和QEMU TCG/SMP1均通过；GCC/Clang覆盖均受上述登记观测缺口限制。
- `python3 -m unittest discover -s tests -v`：10/10通过；`python3 -m py_compile tools/*.py tests/*.py`和`git diff --check`通过。

边界：这证明Zero当前endpoint owner-death公开状态可被ones消费，不证明service crash后的正式重启策略、所有待者唤醒交错、最终进程资源回收或public completion协议；仍不将root dump当业务结果。

### 迁移欠账同步与第一确认切片

源码基线：Zero `c41766bd1ddbb99d0c44ff15edbe912cfb72411e`，同步前工作树干净；ones仍为未提交工作树。本轮仅文档，不产生新host/guest运行证据。

唯一确认顺序见`PLAN.md`，第一项`ONS-007-A-MCFG`候选归`doc/firmware-service-audit.md`。`DEV-001`完整解释器、`DEV-004`rich设备策略、`DEV-007`integration交付是未闭合职责，不据扫描启动工程。production embedded root已退；已删除driver不列作可搬代码。`RT-003`及Root自述/报告对象保持暂停。

本轮直接重读`pci.c:15-103`与ones `parent.c:115-133`、`child.c:15-19`，核实MCFG表内借用及waiter证据边界；扫描其余模块的结论沿用只读审计，不冒称本轮重新构建或执行。

## ONS-007-A1：host目录与闭包实验

以下为目录模型首轮历史证据；后续真实库执行和复审处置见本节下文，不标整体A1完成：

- A1.1/A1.2：`services/firmware_service/src/table_directory.py`实现RO目录、signature多实例索引、orig_base子区间解析、XSDT/RSDT→FADT→DSDT闭包及typed拒绝。包含重复地址、原地址重叠、目录越界、元数据与字节不符、stale generation和预算检查。动态userspace table身份未实现，输入仅为单snapshot generation。
- A1.3：新建bytearray复制完整SDT，验证两个副本、mutable外部源、其他snapshot字节不被改变；源view为只读。该结果不是Zero memory object创建/映射证据，也不是DataTableRegion执行。
- A1.4：未执行uACPI、namespace或guest。建议先批准使用本地Zero uACPI为显式host外部依赖，保持不下载、不导入源码、不改Kernel；接线调查见`firmware-service-audit.md`。
- A1.5：第一轮fresh review `deleg_c67a1637`实际独立执行12项firmware测试通过。ACCEPTED两项finding：builder在预算检查前消费全部输入；构造坏输入泄漏普通ValueError。已改为每次追加前预算拒绝及typed错误，并加消费次数/短表/零generation/地址溢出证人；尚待定向复核。review不能替代guest或库执行。

复跑入口（output必须新建）：

    python3 tools/verify_firmware_model.py --output out/new-firmware-model

直接证据：`out/firmware-model-reviewed/evidence.json`记录最终模型/测试/验证脚本SHA-256、正常全套测试日志，以及逐项移除generation、kind、checksum、orig-range overlap、complete-copy检查后各自命中的具体FAIL。修改只在临时clone，正常源码不变。第一轮checksum mutation被另一NOT_FOUND拒绝遮蔽，保留`out/firmware-model-first/`失败记录；最终改为只损坏root creator字段而保持引用合法，mutation明确观察到缺checksum检查会放行。

两仓状态：Zero HEAD仍`c41766bd1ddbb99d0c44ff15edbe912cfb72411e`，仅原有`doc/status/current_todo.md`差异；ones全部为未提交工作树。不commit/push。本切片没有运行QEMU或Zero生产构建。

### A1.3/A1.4：真实本地uACPI host执行

维护者已批准“仅接本地uACPI的host实验”；输入固定Zero现有MIT库commit `9c9b26d6291a1cdd9014cc5bb6b03e596697cbfd`，要求库工作树干净。库source group取自其`source/files.cmake`；没有下载、复制库或修改Zero。`tools/verify_firmware_bootstrap.py`是可选入口，不被普通ones构建/单测隐式导入。

真实执行：iasl编译自有`namespace.asl` → GCC/Clang编译完整uACPI及`host_osl.c`为host shared library → ctypes OSL调用目录resolver取得private table backing → `uacpi_initialize` → `uacpi_namespace_load` → eval。

- 正常：initialize与namespace均返回0，`ANSW`返回42；`COPY`真实执行DataTableRegion写OEM revision并返回`0x12345678`，private DSDT字节匹配，原snapshot全字节不变。
- 未登记SystemMemory：`HWRD`触发`0x0dead000`地址map，resolver返回NOT_FOUND，OSL返回`UACPI_MAP_FAILED`，eval返回1（mapping failed），没有raw physical fallback。
- checksum合法但root引用未登记：initialize返回1，不执行namespace；缺DSDT、坏DSDT checksum、表声明长度超snapshot：initialize可返回0，但namespace返回6（NOT_FOUND），不得把initialize单独成功称bootstrap通过。
- GCC、Clang均使用UBSan/no-recover和`-Werror`，各五种输入实际通过；Clang首次因shared UBSan runtime未链接而失败，已显式使用其shared runtime与rpath，保留失败证据，不冒称首次PASS。

证据：`out/firmware-bootstrap-gcc-final/evidence.json`、`out/firmware-bootstrap-clang-linked/evidence.json`。每份保存精确编译命令、状态、库输入/产物SHA-256、结构化OSL请求及eval结果。历史失败为`out/firmware-bootstrap-gcc-first/`与`out/firmware-bootstrap-clang-final/`；前者暴露checksum坏例可能到namespace才失败，后者为链接设施问题。

复跑（从ones根目录，新output）：

    python3 tools/verify_firmware_bootstrap.py --uacpi ../zero/src/third-party/uacpi --output out/new-firmware-bootstrap --cc gcc

Clang用`--cc clang`。回归`python3 -m unittest discover -s tests -v`实际24项通过，归档于`out/firmware-bootstrap-regression.json`。host fixture是hardware-reduced、单线程且有限表集合；尚未验证真实固件、Zero memory object、guest、FACS/SCI、动态Load生命周期或最终ABI。bootstrap复审`deleg_f6e1b201`进行中，不先标A1.5完成。

补充反向证人：`tools/verify_firmware_bootstrap_mutations.py`先核构建输入及shared library/AML摘要，再复用已通过的产物；仅在临时副本改变接线。实际命令：

    python3 tools/verify_firmware_bootstrap_mutations.py --artifacts out/firmware-bootstrap-clang-linked --output out/firmware-bootstrap-negative

green正常返回0；跳过namespace、跳过`COPY`、把未登记地址错误alias到private DSDT三种变体均返回1，并输出完整结构化语义结果。最后一项直接观察`HWRD`错误成功，正常验收拒绝该结果；不执行raw physical map，也不故意写RO snapshot制造宿主segfault。证据为`out/firmware-bootstrap-negative/evidence.json`。这证明三个具体接线错误会被验收抓住，不扩展为RO page protection或全部OSL policy证明。

### Bootstrap复审处置：`deleg_f6e1b201`

三项中级finding均ACCEPTED并修复，定向fresh复核`deleg_318cb292`均判CLOSED，未新增finding；复核只读源码和既有evidence，不冒称重新构建：

- snapshot别名oracle：改成运行前后独立SHA-256，evidence保存两份摘要及private DSDT写前/后OEM revision；不以同一bytes引用的相等比较证明native写隔离。
- HWRD宽泛失败：固定`UACPI_STATUS_MAPPING_FAILED`及`(0xdead000,4,not_found)`；对其注入`INTERNAL_ERROR`的定向测试实际先FAIL、修后PASS。hardware callback计数0仅证明这些callback未执行，SystemMemory拒绝单独在resolver记录。
- checksum因果证据：坏例必须完整映射DSDT且没有resolver拒绝；新增同字节修改、仅修复checksum的成功对照`checksum-repaired`，真实namespace及COPY均成功。NOT_FOUND仍是该库路径的终态，不重标成BAD_CHECKSUM。其余负例固定准确地址/长度/错误tuple。

修后同一verifier在GCC/Clang+UBSan各运行六模式，命令同上，output分别为`out/firmware-bootstrap-gcc-review-fixed/`、`out/firmware-bootstrap-clang-review-fixed/`，均exit 0。三项显式oracle回归命令为`python3 tools/test_firmware_bootstrap_oracle.py out/firmware-bootstrap-clang-review-fixed`；不会由普通unittest隐式引入外部库。三个接线mutation也重跑，`out/firmware-bootstrap-negative-review-fixed/evidence.json`全部命中具体FAIL。默认24项unit回归通过。

旧GCC `gcc-final`记录的是Clang链接设施修复前的verifier identity，不能与旧Clang结果合称同一脚本运行；新两份evidence替代其作为当前验收入口，旧目录保留追溯。复审确认private backing正常路径存活至reset、map sentinel正确，无当前越界raw fallback；callback没有用途参数，仍只证明登记地址对应private表、未登记地址拒绝，不证明全部SystemMemory访问拒绝。

### 2026-10-24 联合 smoke 复跑（Zero 设备 ABI epoch 2 后）

用当前 Zero（HEAD `11b7e76`，设备 ABI epoch 2、P2a ECAM protect）的 VT-d build-inputs 复跑 `child-wait`：

    python3 tools/smoke.py --zero ../zero \
      --kernel ../zero/output/scaffold-results/debug/20261024T140858.619403Z-debug-169182/build-inputs \
      --firmware /usr/share/ovmf/OVMF.fd --build out/child-wait --output out/new-child-smoke-vtd

结果：PASS。dump 包含 `zero.dump.root-terminal.experimental`，`main_state=exited`、`main_source=thread-exit`；kernel build identity `4dd8f6e0197f...`，EFI SHA-256 `46193db8...`，ones root.bnd `d21ebd2e...`。证据在 `out/new-child-smoke-vtd/`。

说明：第一次误用 `production-generic-acceptance-completion` 的 build-inputs，该变体没有 VT-d 隔离前提，按设计在 `source-isolation` 拒绝发布 root；不是 ones 回归。异常路径 `child-wait-bad` 仍被 runner 判为 `root main terminal facts mismatch`，ONS-002-B 的 USER_FAULT/回收门禁仍未闭合。另：Zero 已移除 uACPI，本文档上方 firmware bootstrap 的复跑命令已不可执行；uACPI 已按同一 pin 迁入 `third_party/uacpi`，复跑用：

    python3 tools/verify_firmware_bootstrap.py --uacpi third_party/uacpi --output out/new-firmware-bootstrap --cc gcc

### 2026-10-24 uACPI submodule 与 host 复跑

ones 以 submodule 引入 uACPI：`.gitmodules` 指向 `https://github.com/uACPI/uACPI`，pin 为 tag `6.0.0`（`9c9b26d6291a1cdd9014cc5bb6b03e596697cbfd`，MIT）。不修改第三方源码；升级须同时改 pin 与 `tools/verify_firmware_bootstrap.py` 的 `PIN`。host 验证只覆盖接线，不重新验证 uACPI 实现本身。

GCC 与 Clang 各六模式（normal、bad-reference、bad-checksum、checksum-repaired、missing-dsdt、bad-length）均通过，证据在 `out/firmware-bootstrap-submodule-gcc/evidence.json` 与 `out/firmware-bootstrap-submodule-clang/evidence.json`，`uacpi_commit=9c9b26d...`。这是 host 私有 snapshot 的证据，不是 guest ACPI 输入或设备 publication 的证明。

### 2026-10-24 S1：uACPI PNP0501 发现原型（host）

    python3 tools/verify_device_producer.py --output out/device-producer-gcc-final --cc gcc

- 合成 DSDT：`\_SB.COM2`（`PNP0501`、`_UID 2`、`_CRS` IO `0x2f8/8` + IRQ 3 level/high）。
- uACPI 枚举 namespace，求 `_HID`/`_UID`/`_CRS`，输出 candidate：locator `LEGACY_IO 0x2f8/8`、class `16550`、instance `COM2`、PIO `0x2f8/8`、IRQ 3 level/high。
- GCC 与 Clang 均 PASS；坏 `_CRS`（`Memory32Fixed`）返回 -7 且不产出记录。
- 证据：`out/device-producer-gcc-final/evidence.json`、`out/device-producer-clang-final/evidence.json`。
- 边界：host 私有快照；没有 publish syscall、claim、driver 或 guest 证据。
- 实现警告：uACPI 的 `uacpi_resource` 类型化数据在 union 成员（`resource->io`/`resource->irq`）里，不能把 `resource` 强转成 `uacpi_resource_io *`；强转会读到头部字段并得到全 0。

### 2026-10-24 G1：COM2 claim 切片（guest）

`tools/build.py --program device-claim` 新增一个窄消费者：root 打开 catalog/scan 找到 COM2 locator（LEGACY_IO 0x2f8/8），创建 INERT child，按公开 profile 记录提出 PIO+IRQ claim，解析 proposal install records 得到 receipt/control/bundle/pio/irq 句柄，commit 后等待 receipt COMMITTED；child 通过安装到它表里的 PIO cap 初始化 UART 并写 `G`。父进程 WAIT 正常退出后 revoke control，receipt 到 TERMINAL_RELEASED。

    python3 tools/export_abi.py --zero ../zero --consumer device --output out/abi-g1
    python3 tools/build.py --abi out/abi-g1 --packer ../zero/scripts/pack-root-bundle.py --program device-claim --output out/device-claim-g1b
    python3 tools/smoke.py --zero ../zero --kernel ../zero/output/scaffold-results/debug/20261024T140858.619403Z-debug-169182/build-inputs --firmware /usr/share/ovmf/OVMF.fd --build out/device-claim-g1b --output out/device-claim-g1b-smoke

结果：runner exit 0，`main_source=thread-exit`；`receipt/com2.log` 末尾字节 `0x47`（`G`），bundle `9500f0cb…`，com2.log `39ce2b07…`。这是 guest 真实 claim/PIO 证据，不是 host 合成。

负例（固定红例状态，runner 非零是预期）：
- `--bad-rights`：child 创建时不安装 `INSTALL_CAPABILITY`，`CLAIM_PROPOSE` 必须 `-EPERM`；命中后 process-exit 201（`0xc9`）。证据 `out/device-claim-bad-rights3-smoke/`，bundle `677365f7…`。
- `--bad-expectation`：把 PIO `view_resource_key` 改坏，`CLAIM_PROPOSE` 必须 `-EINVAL`；命中后 process-exit 202（`0xca`）。证据 `out/device-claim-bad-key2-smoke/`，bundle `200eb3ec…`。
- stale generation：guest 侧没有 publish/update 入口，无法构造；由 Zero host 单测 `unittests/device_discovery_test.c` 的 `discovery_describe_and_stale_test` 覆盖旧 view 值 `-ESTALE`、新 view 值 0，`./scaffold debug-matrix host-unittest` 4/4 PASS。

工具修正：`--bad-expectation` 原来只在有 child_sources 时加宏，`device-probe` 会被静默忽略；现对所有 program 生效。`--bad-rights` 允许 `device-claim`。Zero runner 把 `com2.log` 加入成功 receipt，避免成功路径丢掉第二串口证据。ones 自身 `out/abi-device` 也按当前 Zero 头重新导出；旧快照没有 `DEVICE_LOCATOR` 记录，导致 `test_device_probe_build` 编译失败。

未覆盖：publish syscall/update、退休/换代/incarnation 变化、PCI、IRQ 投递/服务、display/PS2；ONS-003-A 仍不是完整完成。

### 2026-11-07 T-FW-4a：guest 消费 firmware window

Zero 已交付 construction epoch 3 的 `FWMW` attachment（window handle、region count、
RSDP physical）。ones root 新增最小消费者，不启动 uACPI：

- 从 `bootstrap_open` 找到 `FWMW`，拒绝 missing/ABSENT/零 handle/零 region；
- 只用 `FWMW.rsdp_physical` 定位 window region，不读取 FWTB snapshot，不扫描全内存；
- 通过 `FIRMWARE_WINDOW_MAP` 只映射 RSDP 所在 4 KiB 页，校验 `RSD PTR ` 与 v1 checksum，
  再用 `FIRMWARE_WINDOW_UNMAP` 撤销；成功以 `thread-exit` 结束。

复跑命令（新 output）：

    python3 tools/export_abi.py --zero ../zero --consumer firmware --output out/abi-firmware
    python3 tools/build.py --abi out/abi-firmware --packer ../zero/scripts/pack-root-bundle.py --output out/build-fw
    python3 tools/smoke.py --zero ../zero \
      --kernel ../zero/output/scaffold-results/debug/<production-vtd-run>/build-inputs \
      --firmware /usr/share/ovmf/OVMF.fd --build out/build-fw --output out/smoke-fw

实际结果：runner exit 0，`main_source=thread-exit`，`main_status_state=not-applicable`；
说明 guest 成功消费了 Kernel 交付的真实 window，而非 host 合成表。证据在 `out/smoke-fw/`。

边界：这只证明 RSDP 页读取和 window map/unmap 接线；uACPI initialize/namespace、
XSDT/RSDT/FADT/DSDT 解析、OSL alloc/mutex、OpRegion/SCI/GPE 均未接入。`FWTB` snapshot
仍是 Kernel 生成的过渡事实，但 ones root 当前路径不依赖它。

### 2026-11-07 T-FW-4b：guest uACPI initialize/namespace_load

在同一 FWMW/window 路径上接入 freestanding uACPI（`third_party/uacpi`，pin 不变）：

- root 预映射全部 window region 到 `0x60000000..0x70000000` 的只读 VA；
  `uacpi_kernel_map` 只在这些 region 内做物理到 VA 换算，未登记地址返回
  `UACPI_MAP_FAILED`；
- uACPI heap 由 8 MiB `memory_object` 创建并映射为 RW，bump allocator 只服务本次
  root 生命周期；
- PCI/IO read 返回 `0xFF`、write 为 no-op，IRQ handler 只登记软件 token；
  这是“无硬件 authority”的显式 stub，不产生真实 PCI/IO/IRQ effect；
- `uacpi_initialize`（NO_ACPI_MODE、bad checksum/signature fatal、proactive checksum）
  与 `uacpi_namespace_load` 均返回 0，随后通过 `uacpi_namespace_root` 找到 `\_SB`。

复跑：

    python3 tools/build.py --abi out/abi-firmware --packer ../zero/scripts/pack-root-bundle.py --program uacpi --output out/build-uacpi
    python3 tools/smoke.py --zero ../zero --kernel ../zero/output/scaffold-results/debug/<production-vtd-run>/build-inputs --firmware /usr/share/ovmf/OVMF.fd --build out/build-uacpi --output out/smoke-uacpi

结果：runner exit 0，`main_source=thread-exit`；证据在 `out/smoke-uacpi/`。
边界：没有验证 `_INI`、设备枚举、OpRegion/PIO/PCI 实际访问、SCI/GPE、驱动或
FACS；`namespace_load` 成功不等于设备已发布。T-FW-4a 的 RSDP 只读证据仍保留。

### 2026-11-07 T-FW-5a：root 不再依赖 snapshot

Zero 删除 ACPI snapshot builder 和 FWTB 生产路径后，用同一 ones `uacpi` bundle 重新跑
production smoke：runner exit 0，`main_source=thread-exit`，uACPI initialize/namespace_load
仍返回 0。证据在 `out/smoke-uacpi-nosnap/`。

边界：T-FW-5b 已删除 FWTB key/payload 和 `out_fwtb` 参数，construction epoch 4；
用新 ABI snapshot 重建的 ones `uacpi` bundle 再次 smoke 通过（thread-exit）。

### 2026-11-07 T-FW-5b：construction epoch 4

FWTB key/payload 和 `bootstrap_open` 的 `out_fwtb` 参数已删除；ones 重新导出 ABI snapshot、
重建 `uacpi` bundle 后，production smoke 仍为 runner exit 0 / `main_source=thread-exit`。
证据在 `out/smoke-uacpi-epoch4/`。

### 2026-11-07 guest firmware probe：uACPI 真实 COM2 发现

新增 `tests/firmware_probe` 窄程序（`tools/build.py --program firmware-probe`）：

- 用 FWMW + firmware window 建立 guest uACPI；
- 遍历真实 QEMU namespace，按 `_HID` 找 `PNP0501`；
- 校验 `_UID == 2`，读取 `_CRS` 并校验 COM2 `IO 0x2f8/8`、`IRQ 3`；
- 只读 `_HID/_UID/_CRS`，不做 PCI/IO 访问，不产生硬件 effect，也不发布设备。

复跑：

    python3 tools/build.py --abi out/abi-firmware --packer ../zero/scripts/pack-root-bundle.py --program firmware-probe --output out/build-fwprobe
    python3 tools/smoke.py --zero ../zero --kernel ../zero/output/scaffold-results/debug/<production-vtd-run>/build-inputs --firmware /usr/share/ovmf/OVMF.fd --build out/build-fwprobe --output out/smoke-fwprobe

结果：runner exit 0，`main_source=thread-exit`。退出码已在程序内区分 bootstrap/window/uACPI/未找到/
_UID/_CRS/范围错误；该证据不是设备发布或 PIO/IRQ authority。证据在 `out/smoke-fwprobe/`。

### 2026-11-07 publish probe：公开 PUBLISH 首次路径

新增 `tests/publish_probe`（`tools/build.py --program publish-probe`）：

- 用公开 `CATALOG_OPEN` 取得带 `PUBLISH=bit4` 的 catalog cap；
- 构造 `zero_experimental_device_publish_request_t`，发布一个不在 Kernel 静态
  COM2 profile 中的 `LEGACY_IO 0x3f8/8` 测试 locator；
- 首次发布返回 0，重复同 locator 返回 `-EEXIST`；
- `expected_generation=1` 的相同 evidence/resources update 返回 0；
  再用旧 generation 返回 `-ESTALE`，`expected_generation=2` 再次 update 返回 0；
- 不 claim、不触碰硬件，不证明 COM2 动态目录迁移或发布后 claim。

复跑：

    python3 tools/export_abi.py --zero ../zero --consumer device --output out/abi-device
    python3 tools/build.py --abi out/abi-device \
        --packer ../zero/scripts/pack-root-bundle.py \
        --program publish-probe --output out/build-publish-probe
    python3 tools/smoke.py --zero ../zero \
        --kernel ../zero/output/scaffold-results/debug/<production-run>/build-inputs \
        --firmware /usr/share/ovmf/OVMF.fd \
        --build out/build-publish-probe --output out/smoke-publish-probe

结果：GCC/TCG/SMP1 runner exit 0，`main_source=thread-exit`。证据在
`out/smoke-publish-probe/`。

### 2026-11-07 COM2 动态发布 claim

Kernel 删除 `main.c` 的静态 COM2 发布后，ones root 在 `device_claim_probe` 中先构造
公开 PUBLISH 请求提交 COM2，再走原有 catalog scan / claim / child PIO 路径。

证据：

    out/smoke-device-claim/
        runner exit 0
        main_source=thread-exit
        receipt/com2.log = "G"

该证据证明 PUBLISH -> claim -> 0x2f8 effect。随后 `device_claim_probe` 改为调用
`ones_firmware_discover_com2()`：先从 FWMW/window 建立 uACPI、查找 PNP0501/UID2、
读取 _CRS，再把发现到的 IO/IRQ 填入 PUBLISH request；QEMU 已跑通
uACPI discovery -> PUBLISH -> claim -> 0x2f8（"G"）。`firmware-probe` 仍保留为
只读发现窄证人。

### 2026-11-07 PCI window OPEN/DESCRIBE probe

新增 `tests/pci_window_probe`（`tools/build.py --program pci-window-probe`）：

- root 通过公开 `CATALOG_OPEN` 取得带 `DESCRIBE_HARDWARE` 的 catalog cap；
- `ZERO_EXPERIMENTAL_PCI_WINDOW_SYSCALL_OPEN` 打开当前启动 MCFG index 0；
- `DESCRIBE` 校验 segment/start_bus/end_bus/length/window_index，未读取 physical base；
- 映射 2 MiB ECAM（PMD leaf），读取 bus0/dev0 vendor ID（非 `0xffff`），再 UNMAP/CLOSE；
- 不发布 PCI device、不 claim。

结果：production EFI/QEMU runner exit 0，`main_source=thread-exit`。证据在
`out/smoke-pciwin/`。该证据覆盖 4K/2M MAP/UNMAP、misaligned `-EINVAL`、重复 VA `-EEXIST`、
close-with-mapping、catalog close 吊销、256 MiB 全窗口映射、第二个
2 MiB 块冲突后的整体回滚，以及 bus0 枚举找到 Bochs VGA
`1234:1111/0x030000` 并通过 Kernel config 复核 PUBLISH；错误 vendor 的 update
被拒绝，正确记录可从 catalog scan 取得；BAR 长度由 Kernel 的
`pci_function_query_bar_info` 生成，sizing 失败按 0，caller 不提供 resource。

`pci-window-probe` 继续扩展到 PCI MMIO claim 与 framebuffer：

- root 从 catalog scan 取得 Bochs VGA view，按 view 里的每个 MMIO aperture
  构造 profile，propose/commit 后 receipt 到 COMMITTED；
- Kernel 侧 `DEVICE_CLAIM_BACKEND_PCI_MMIO` 为每个 aperture 独立建立
  physical lease；窗口内 aperture 先拆 bootstrap direct-map alias 再登记
  `DIRECT_MAP_QUARANTINED` publication；
- child 用安装到它表里的 MMIO cap 映射 LFB，从 BAR2 的 Bochs dispi 寄存器
  读出真实 `1280x800x32`，按 pitch/bpp 填满整屏渐变，显式 UNMAP 后退出；
- `scaffold` QMP `screendump`（`ZERO_QEMU_SCREENDUMP`）在 root 终止事实
  到达后截帧，像素采样确认全屏无未填充区域。

结果：runner exit 0，`main_source=thread-exit`。证据在 `out/smoke-vga25/`
（`frame.ppm`/`frame.png`）。

历史红证人：在 Kernel 补上 MMIO publication 之前，`CLAIM_COMMIT` 返回
`-ENOENT`（状态 `0x5002`）；该断言一度固定在 probe 里，接上后改回成功路径。

## ONS-003-D 前置：PS/2 固件发现（guest）

新增 `tests/ps2_probe`（`tools/build.py --program ps2-probe`）与
`runtime/src/ps2_discovery.c`：

- 只读发现 PNP0303，读 `_CRS`，返回控制器端口与 IRQ；
- 断言 QEMU q35 的实际形状：两个单字节端口 0x60/0x64、IRQ 1、edge/high；
- 不访问 IO、不发布设备、不 claim。

结果：production EFI/QEMU runner exit 0，`main_source=thread-exit`，
没有命中任何断言失败分支。证据在 `out/smoke-ps2/`。

这条只证明固件侧事实可被 ones 读到。控制器初始化、扫描码读取、
按键事件仍需要 Kernel 侧先支持"一个 claim 持多个 PIO 范围"与
端口独占（Zero `af82187`、`d1ecb9c` 已落地），以及 locator 身份换代
（Zero `doc/roadmap/legacy-locator-identity.md`，待确认）。

## ONS-003-D 进展：控制器状态机与 capability 适配

- `drivers/ps2/src/controller.c`：i8042 状态机。关 AUX 转发、清 translation、
  显式设 Set 2 并读回确认、使能扫描；输入缓冲等待有界，超时失败不死等。
- `runtime/src/ps2_capability.c`：把两个已安装的 PIO capability 适配成
  控制器需要的 read/write 回调；端口号到 handle 的映射由调用者给出，
  未知端口直接失败。
- `tests/test_ps2_controller.py`：host 跑同一状态机，覆盖配置字节正确、
  无数据不阻塞、正常取字节、AUX 字节被拒、扫描码进解析器、
  输入缓冲常满时初始化失败。GCC/Clang 都跑。

未完成：guest 侧 claim。`LEGACY_IO` locator 只能表达一段连续端口，
PS/2 的两个不连续端口（0x60/0x64）无法用现有 locator 描述。
需要 Zero 侧 locator 换代（`doc/roadmap/legacy-locator-identity.md`）。
Kernel 侧的 PS/2 claim backend 与多 PIO 租约已经就绪（Zero `0661592`）。
（已由下面 ONS-003-E 关闭。）

## T-LIO-3 完成：locator 换成固件身份

Zero 侧新增 `FIRMWARE_DEVICE` locator（`_HID` 8 字节 ASCII + `_UID` +
"是否声明过 `_UID`" 位），删除 `LEGACY_IO`。端口、MMIO、IRQ 只出现在
resources 里，不再参与设备身份。

ones 侧同一次迁移：`device_probe`、`device_claim_probe`、`publish_probe`
改用固件身份发布；`firmware_devices` 的 producer 从真实 DSDT 读 `_UID`，
QEMU 的 COM2 是 `PNP0501` / `_UID = 2`。

证据：`device-claim` guest smoke `main_source=thread-exit`（发布、claim、
child 通过 PIO cap 访问全部成立）；`pci-window-probe` 全屏渐变无回归
（1280×800，黑像素 0.000）。

## ONS-003-E 完成：PS/2 claim 与 guest 读取扫描码

`tests/ps2_probe` 在上一轮 publish + catalog 复核之上加 claim：
root 用 `CLAIM_PROPOSE/COMMIT` 为 INERT child 认领 `0x60`/`0x64` + IRQ 1
（三个资源 key 11/12/13，profile 内按 key 递增），把两个 PIO cap 与 IRQ cap
装进 child 表；child 只消费这些 cap，自己初始化 i8042 并轮询状态端口。

- `drivers/ps2/src/controller.c`：新增 `ones_ps2_flush()`，初始化先排空输出
  缓冲再握手。上一版没有这一步：QMP 早到的按键字节会被当成配置字节读走，
  后面的 ACK 校验随之失步。host 覆盖了“残留字节被丢弃”与“AUX 残留同样丢弃”。
- `tests/ps2_probe/src/child.c`：新 child；链接生产 `controller.c` +
  `ps2_capability.c` + `runtime/src/syscall.c`，镜像 1933 bytes（预算 4096）。
- `tools/build.py`：`child_extra` 支持把额外 TU 编进 child；`drivers/` 纳入
  私有 include 闭包（与 `runtime/src` 同级）。
- Zero 侧（同一轮）：scaffold production runner 增加可选 QMP `send-key` 注入，
  默认关闭；注入借用 runner 自己那条 QMP session，并在 screendump/quit 前断开。

判据（GCC Debug / QEMU TCG / q35 + Intel IOMMU / SMP1）：

| 变体 | 输入 | 结果 |
|---|---|---|
| 正向 | `send-key a`（1s 间隔，每次 5 条 send-key 全被接受） | `main_source=thread-exit`，4/4 次 |
| 负例 1 | 不注入 | `main_source=process-exit`，`main_status=0x3c`（60：无字节） |
| 负例 2 | `send-key b` | `main_source=process-exit`，`main_status=0x3e`（62：有字节但非期望 make code） |

`0x3c`/`0x3e` 说明正向那次确实需要注入的按键：没有按键时 child 一个字节都
读不到，键不对时能读到字节但不匹配。`0x1c` 是 Set 2 下 `a` 的 make code，
所以这条也证明确实关掉了 translation。

命令：

    python3 tools/export_abi.py --zero ../zero --output out/abi-device-ps2claim --consumer device
    python3 tools/build.py --abi out/abi-device-ps2claim \
        --packer ../zero/scripts/pack-root-bundle.py --program ps2-probe \
        --cc gcc --output out/build-ps2-claim
    python3 tools/smoke.py --zero ../zero \
        --kernel ../zero/output/scaffold-results/debug/20261114T123505.220774Z-debug-30139/build-inputs \
        --firmware /usr/share/ovmf/OVMF.fd --build out/build-ps2-claim \
        --output out/smoke-ps2-claim-4 --send-keys a --send-key-interval 1 --send-key-limit 20

identity：kernel build-inputs `79663f44…`，EFI `c35d6dcf…`，`root.bnd`
`d6a3bf49…`，`init.elf` `e13dc792…`，child.bin `02af8856…`（1933 bytes）。证据目录
`out/smoke-ps2-claim-4/`（正向）、`out/smoke-ps2-nokey/`、`out/smoke-ps2-wrongkey/`
（两个负例，同一 `root.bnd`）。

未覆盖：IRQ 投递（child 轮询状态端口，`IRQ_ARM/WAIT` 未用）、`decode.c` 在
guest 的按键事件、退休/换代、真实硬件。

## ONS-003-F 完成：IRQ 投递（ARM → WAIT → DELIVERY → ACK）

child 不再轮询状态端口。初始化 i8042 后（配置字节已打开键盘中断）先
`ones_ps2_flush()` 排空残留，再 `IRQ_ARM`，然后阻塞在 `IRQ_WAIT`：
等到投递才 `IRQ_DELIVERY_READ`（校验 `delivery_sequence != 0` 且
`delivery_identity.high == delivery_sequence`），之后才去数据端口取那一个
字节；只有取到期望的 make code 才用 `ACK(KEEP_MASKED)` 清 outstanding。

- 关键顺序：**读端口的动作排在 WAIT 返回之后**，所以这一次成功本身就说明
  收到了一次真实 IRQ 投递，不是“碰巧有字节可读”。
- `ACK` 的 flags 不能为 0（Kernel 拒绝）：成功路径用 `ACK_KEEP_MASKED`，
  重试用 `ACK_REARM`。
- 循环里有两类不致命情形：投递到了但端口没字节（初始化期间被 IOAPIC 锁存的
  旧边沿，ACK+REARM 继续，上限 8 次）；字节到了但不是期望键（记下后
  ACK+REARM 继续）。两者都不用“假装成功”收场。
- root 侧新增两项 install 断言：IRQ cap 的 `operation_rights` 必须等于
  `IRQ_RIGHT_MASK`（ARM/WAIT/DELIVERY_READ/ACK/MASK 全给），两个 PIO cap 必须
  等于 `PIO_RIGHT_MASK`。child 要用哪些权限，就在 proposal 里要全。

判据（同一 `root.bnd`，GCC Debug / QEMU TCG / q35 + Intel IOMMU / SMP1）：

| 变体 | 输入 | 结果 |
|---|---|---|
| 正向 | `send-key a`（1s 间隔） | `main_source=thread-exit`，3/3 次 |
| 负例 1 | 不注入 | `main_source=process-exit`，`main_status=0x3c`（60：一次投递都没有） |
| 负例 2 | `send-key b` | `main_source=process-exit`，`main_status=0x41`（65：有投递但没等到期望按键） |

负例 2 是关键：IRQ 链通、事件也来了，但没有一次带来 `0x1c`，所以“投递到达”
和“按键正确”是两个独立断言，不是同一件事。

identity：EFI `c35d6dcf…`，`root.bnd` `cf89a3eb…`，child.bin `cd16c8e7…`
（2380 bytes）。证据目录 `out/smoke-ps2-irq/`（正向）、`out/smoke-ps2-irq-nokey/`、
`out/smoke-ps2-irq-wrongkey/`。

未覆盖：一投递多字节/coalesce 的实际行为（QEMU 下未制造）、`decode.c` 在 guest
的按键事件、退休/换代（revoke 时 IRQ 仍 masked）、真实硬件。

## ONS-003-G：扫描码解析接进 guest，中断处理读干缓冲

child 现在把数据端口读到的字节直接喂给生产解析器 `drivers/ps2/src/decode.c`
（同一次 `child_extra` 链接），判定条件是“同一个键先 press 再 release”，
`F0` 前缀那次必须 `ACK+REARM` 才等到下一条投递——`ACK_REARM` 从只在错误路径
变成真实用到的路径。

这一轮抓到一个真问题：**edge IRQ 下，中断处理只读一个字节会让 IRQ 线一直保持高**。
队列非空 ⇒ 状态端口 OBF 一直置位 ⇒ QEMU 不产生新的上升沿 ⇒ 后续 `ACK+REARM`
等到的只是超时。表象是 `main_status=0x41`（65，“有投递但配不出 press+release”），
很容易被误读成“按键没到”。正确形状是一次投递把缓冲读干（有界，本 probe 上限 8
字节），线才会落下、下一次按键才有新边沿。

另一处语义修正：`ps2_key_byte()` 返回 -1 是“这个字节不在第一消费者支持的键集里”，
不是协议错误。真实键盘会送来未映射的键，把它当致命会让驱动因为一个 F1 就退出；
现在计为“无事件”继续等。

判据（同一 `root.bnd`，GCC Debug / QEMU TCG / q35 + Intel IOMMU / SMP1）：

| 变体 | 输入 | 结果 |
|---|---|---|
| 正向 | `send-key a`（1s 间隔） | `main_source=thread-exit`，3/3 次 |
| 负例 1 | 不注入 | `main_source=process-exit`，`main_status=0x3c`（60：一次投递都没有） |
| 负例 2 | `send-key b` | `main_source=process-exit`，`main_status=0x41`（65：有投递，但没配出 0x1c 的 press+release） |

identity：EFI `c35d6dcf…`，`root.bnd` `0d47ca98…`，child.bin `cb39c3bd…`
（2699 bytes）。证据目录 `out/smoke-ps2-event/`、`out/smoke-ps2-event-2/`、
`out/smoke-ps2-event-3/`（正向）、`out/smoke-ps2-event-nokey/`、
`out/smoke-ps2-event-wrongkey/`（负例）。

收尾只删了注释（不改变代码）：`child.bin`/`root.bnd` 的 SHA-256 与上面一致，
`out/build-ps2-event/manifest.json` 已按当前源码重建，证据目录也重跑过一遍，
所以 manifest 里的源码摘要与工作树对得上。

未覆盖：input dispatcher 与按键布局（`ONS-003-E`）、一次投递多事件/
`coalesced_count` 的实际行为、退休/换代、真实硬件。

## ONS-003-D 完成：键盘事件跨进程（G-INPUT-1 的 T-INPUT-0…5）

需求树：`doc/ps2-input-tree.md`。这一轮把"驱动内部看到按键"变成"另一个进程收到事件"。

- `tests/ps2_probe` 现在是两个 guest 进程：driver 持三个设备 cap + endpoint SEND；
  client 只持 endpoint RECEIVE。root 建 endpoint（queue_depth 16、inline 16 字节）、
  给两边各派生一份衰减后的 cap，自己不保留收发权。
- `drivers/ps2/src/keyboard.{h,c}`：事件记录（sequence/code/flags/dropped）、
  "客户端以为按着"的 pressed-set、交付失败后的补发路径。发送是非阻塞的：
  队列满就丢这条并计数，下一次喂字节前先补发 release，所以不会永久卡键。
- driver 的成功判据在 sink 里：只有 `endpoint_send` 返回 0 才算交付。
  否则"读到字节但没送到"会假成功。
- 生命周期负例：claim #1 还持着端口时，第二个 claim 的 commit 得 `-EEXIST`；
  revoke 到 `TERMINAL_RELEASED` 后重新 claim 成功，再 revoke 一遍同样到 `TERMINAL_RELEASED`。

过程中确认了两条 Kernel 事实（已写进 Zero `doc/status/current_todo.md`）：

1. claim 生命周期绑在 target process 上——driver 进程一退出，端口租约和 IRQ 就被收回。
   所以"第二个 claimer 抢端口"必须在 driver 还活着（或还没启动）时做；我第一次放在
   driver 退出之后，结果第二个 claim 直接成功（0x12c = 300，commit 返回 0）。
2. 复用一个失败提案的 request identity 再 propose 会得 `-EEXIST`；重试用新 identity。

判据（GCC Debug / QEMU TCG / q35 + Intel IOMMU / SMP1，同一 `root.bnd`）：

| 变体 | 结果 |
|---|---|
| 正向 `send-key a` | `main_source=thread-exit`（driver 0、client 0），2/2 次 |
| 红证人（driver 不发事件） | `main_status=0x46`（70：client 一条事件都没收到） |
| 不注入 | `0x3c`（60：driver 一次投递都没有） |
| 注入 `b` | `0x41`（65：有投递但没有期望键） |

identity：EFI `c35d6dcf…`，`root.bnd` `d648e046…`，driver.bin `ee3f7d5a…`，
client.bin `7eea2079…`。证据目录 `out/smoke-ps2-life/`、`out/smoke-ps2-life-2/`
（正向）、`out/smoke-ps2-red/`（红证人）、`out/smoke-ps2-life-{nokey,wrongkey}/`。

未覆盖：多 client 与焦点（`ONS-003-E`）、鼠标（`ONS-005`）、错位 packet 的 guest 证据
（QEMU 不给注原始字节，只能 host 证明）、retire/replacement、真机。

## ONS-003-D 收口：驱动进程本体也进 `drivers/ps2`

上一轮只有 controller/decode/keyboard 三个模块在 `drivers/ps2/src`，真正的驱动进程
（拿 cap → 初始化 → `IRQ_ARM/WAIT` → 读干缓冲 → ACK）还写在 `tests/ps2_probe/src/child.c`。

现在下沉为 `drivers/ps2/src/driver.{h,c}`：

- `ones_ps2_driver_run(boot, client)` 拥有控制器初始化、投递循环、ACK 与全部失败码；
  何时收尾由 `client->stop()` 决定，事件去向由 `client->sink()` 决定——驱动不认识 endpoint。
- boot 结构只有一个 owner（driver.h）；probe 侧的 `event_handle` 放在
  `tests/ps2_probe/src/probe_boot.h`（显式声明的仓内私有头，build.py 用
  `declared_private` 列出来，不是放宽 include 审计）。
- `ps2_capability.{h,c}` 从 `runtime/src/` 移进 `drivers/ps2/src/`：它是 PS/2 专用适配层，
  留在 runtime 会冒充通用运行时。

判据：正向 `main_source=thread-exit`；不注入 `0x3c`（与重构前同码）。child 映像
3437 B（仍 < 4096）。证据目录 `out/smoke-ps2-driver/`、`out/smoke-ps2-driver-nokey/`。

## ONS-003-F 事件记录加 kind 与"事件源消失"语义

`ones_ps2_event_t` 增加 `kind`（`ONES_PS2_EVENT_KIND_KEY`），并让客户端在驱动退出后
从通道上观察到关闭（root 在 driver 退出后 `SHUTDOWN_SEND`），而不是靠自己的 deadline 结束。

判据：正向 `out/smoke-ps2-close/` 为 `main_source=thread-exit`；去掉 `SHUTDOWN_SEND` 后
变 `main_status=0x4b`（75："press+release 到齐但通道没关"）——这是 R-INPUT-7 的先红证人。
顺带修正：client 现在要求 release 必须跟在 press 之后（44 = 顺序错），不再接受孤立 release。

## ONS-005-A 指针设备只读事实（T-PTR-0）

发现入口改成一次 ACPI 走查同时取 `PNP0303` 与 `PNP0F13`（`ones_ps2_discovery_t` 变成
`keyboard`/`mouse` 两个资源记录），资源按固件原样记录，形状断言留在消费者。

QEMU q35 的事实：`PNP0F13` 存在，`IRQ 12` 为 edge/high，**没有** PIO 窗口。
证据：`out/smoke-ptr0/`（不注入跑到 driver 的 `0x3c`，说明 160..163 均未触发）、
`out/smoke-ptr0-key/`（`main_source=thread-exit`）。

## ONS-005-B（已撤回）静态需求声明

做过一版：`drivers/ps2/member.toml` + `tools/member_manifest.py` 生成启动者用的常量表，launcher 按表
派发并与固件发现结果交叉校验（红证人 121）。**已整体撤掉**：按"内核只做资源仲裁、设备描述归用户态
注册表"的方向，资源值是平台事实、身份是驱动探测结果，静态表是第二份真相来源；交叉校验之所以存在，
正是因为同一份事实写了两遍。多型号/多实例也更适合运行时报告。

保留的结论：驱动的可分发单元形态是"入口 + 运行时需求请求"，不是"入口 + 静态资源表"。

## ONS-006-A 设备表项参考实现（事实段 + 绑定段）

`registry/src/entry.{h,c}`：表项两段、各有 owner。枚举方 publish（代际递增），驱动 bind 时
必须交回自己看到的代际；设备消失由枚举方 retire，绑定失效；重新发现用更高代际让表项回到
`DISCOVERED`。驱动自匹配只查 `DISCOVERED` 且 class 相同的行，查询本身不产生 authority。

状态机：`FREE → DISCOVERED → BOUND → DEAD`，越权/过期/重复都返回明确错误
（`ESTALE` / `EBUSY` / `EPERM` / `ENOENT`），不静默降级。

判据：`tests/test_registry_entry.py` 用 gcc 与 clang 各跑一遍状态机（代际不符拒绑定、
第二个驱动 `EBUSY`、错会话解绑 `EPERM`、设备消失后不可绑定、重新发现清绑定）。
先红证人：把 `ones_entry_bind` 的代际比较改成恒不成立后，该测试 2 例失败；改回即绿。

契约正文在 zero `doc/roadmap/device-registry-record.md`；resource grant 侧在
`doc/roadmap/resource-grant-contract.md`。**未接入 guest**，也还没有服务进程承载这张表。

## ONS-006-B 硬件 resource grant 契约（提案）

写了 resource grant 的记录/派生/撤销后置条件：子集、权利衰减、同父不重叠、形状良构；撤销必须
mask/拆路/撤映射并让子 resource grant 持有者观察到终止。写明与 `pio_lease`、`prepare_isa_irq`、
`quota_domain` 的映射，以及迁移顺序 G1..G4（G4 删除 claim/catalog/PUBLISH 与形状表）。
三处未定项交给维护者：根 resource grant 怎么进 boot、`DERIVE` 链深度、MMIO length 语义。


## ONS-005-C 指针接入：AUX + 第二条 IRQ leaf + 第二个线程

键鼠同主在 grant 模型下落地（没有 claim、没有 Kernel 设备 backend、没有 ABI 改动）。
四条 leaf（PIO 0x60、PIO 0x64、IRQ 1、IRQ 12）各 CREATE 后 INSTALL 进**同一个驱动进程**，
两个线程各自阻塞在自己的 `IRQ_WAIT` 上。

- 控制器参数化：`ones_ps2_controller_init(controller, io, targets)`。键盘独占仍发 0xA7
  关 AUX；键鼠同主发 0xA8 开 AUX、config bit1 置位、再用 `0xD4` 前缀发 `0xF6`（默认值）
  与 `0xF4`（开上报），每条读回 `0xFA`。`read_data_byte_from()` 校验回复来源，AUX 命令的
  ACK 不带 AUX 标记时初始化直接失败（host 第 10 条）。
- 路由在同一把端口锁内：`ones_ps2_take()` 带出来源，`drain_port()` 一次投递读干缓冲，
  按 status bit5 分给键盘解析器或 `drivers/ps2/src/pointer.c` 的三字节包解析器。
- 完成判据只依赖共享状态，所以"指针线程被 IRQ 12 唤醒时顺手读走键盘字节"这种情形下
  键盘线程不需要自己被唤醒；两路都没来就由某一侧在预算内报错（不会空转）。
- 事件记录：`drivers/ps2/src/event.h` 拆出线格式，`kind` 区分 KEY/POINTER，指针载荷
  （dx/dy/buttons）追加在记录末尾（additive，16 → 24 字节）。

判据阶梯（同一 build，只改 QMP 注入；`main_status` 是 root 原样上抛的 guest 状态码）：

| 注入 | `main_source` / `main_status` | 读法 |
|---|---|---|
| `send-key a` + `send-mouse 8,0` | `thread-exit` | 键盘 press+release 与指针 `dx == 8` 都到 client |
| 只有 `send-key a` | `process-exit` `0x15203` | 0x52 = 82：指针侧零投递；低 3 位 0x3 = press+release 已到 |
| 只有 `send-mouse 8,0` | `process-exit` `0x13c04` | 0x3c = 60：键盘侧零投递；0x4 = 指针移动已到 |
| `send-key a` + `send-mouse 0,0` | `process-exit` `0x15303` | 0x53 = 83：指针侧有投递但无位移（空包不产事件） |

`0x1_0000` 是 child 侧的编码标记，低 3 位 = sink 已看到的 press/release/move。

命令：

    python3 tools/export_abi.py --zero ../zero --output out/abi-device-ps2mouse --consumer device
    python3 tools/build.py --abi out/abi-device-ps2mouse \
        --packer ../zero/scripts/pack-root-bundle.py --program ps2-probe \
        --cc gcc --output out/build-ps2-mouse
    python3 tools/smoke.py --zero ../zero \
        --kernel ../zero/output/scaffold-results/debug/20261121T053848.610271Z-debug-405931/build-inputs \
        --firmware /usr/share/ovmf/OVMF.fd --build out/build-ps2-mouse \
        --output out/smoke-ps2-mouse6 --send-keys a --send-key-interval 1 \
        --send-key-limit 20 --send-mouse "8,0"

identity：kernel build-inputs `2f2df04c…`（`production-generic-vtd-deny-all`），`root.bnd`
`709c310e…`，child `3e445bd0…`（4094 B，仍在 4096 预算内——只剩 2 B 余量），
client `da6a00bb…`（567 B）。证据目录 `out/smoke-ps2-mouse6/`（正向）、
`out/smoke-ps2-mouse-nomouse/`、`out/smoke-ps2-mouse-nokey/`、
`out/smoke-ps2-mouse-zero/`（三个负例，同一 `root.bnd`）。

附带修正：

- `build.py` 的 child 分支改成 `-Oz` + 链接 `--gc-sections`（child 映像只有一个代码页，
  之前没开 gc，`-Os` 下本切片 4832 B 超预算）。ps2 child 4094 B，client 567 B。
  注意：只剩 2 B 余量，下一次给驱动加东西前先想清楚放不放得进这一页。
- `tools/smoke.py` 加 `--send-mouse`（→ `ZERO_QEMU_SEND_MOUSE`），kernel 侧
  `production_runner.py` 用 QMP `input-send-event`（rel）每轮送一次，最多 20 轮。

未覆盖：按钮（QEMU 注入只用了 rel）、滚轮/4 字节包、真机、一次投递里键鼠字节交错的极端时序。
`tests/test_ps2_pointer.py` 覆盖了错位/半包/溢出/空包，但那只证解析规则，不证硬件时序。

## ONS-004-B 显存状态面板：MMIO grant 的第一个真实消费者

把"往显存画东西"这条链路走通，用的全是公开 ABI：`ROOT_OPEN(MMIO)` → `CREATE` → `MMIO_MAP`
写显存，没有任何 claim、没有 Kernel 设备 backend、没有改 Zero。

链路（`tests/fb_probe/src/main.c`，全部在 root 内；child 只读统计页）：

1. **PCI 事实**：catalog 打开 MCFG window → 映射 2 MiB ECAM → 枚举 bus0 找到
   `1234:1111/0x030000` → 从 BAR0 读 linear framebuffer 的物理基址（页对齐校验，不硬编码）。
2. **模式事实**：Bochs VBE DISPI 在 I/O 端口 `0x1CE`(索引)/`0x1CF`(数据)。PIO 根空间 → CREATE
   一段 4 字节窗口 → 读 ID 寄存器确认访问宽度（先试 16 位；ID 不是 `0xB0C*` 才退回按字节读
   低/高字节），再读 `xres/yres/bpp/enable`。这次跑出来是 **1280x800x32**——正是"不能假设
   1024x768"的那个理由。
3. **显存**：`CREATE(MMIO, BAR0 base, ceil(pitch*yres/4K))`（只申请真正要写的那一段，不是整个
   16 MiB）→ DESCRIBE 回读 base/length/rights/parent_slot → `MMIO_MAP` 到 `0x60000000`。
4. **输入**：PIO leaf `0x60`/`0x64` + IRQ 12 leaf；`ones_ps2_controller_init(..., POINTER)` 只做
   指针消费者（开 AUX、清键盘中断位、不碰扫描码），单线程 `IRQ_WAIT → DELIVERY_READ →
   读干缓冲 → 指针包解析 → ACK+REARM`。
5. **画**：每个真实位移重画一帧。面板三行方块 = ISR 投递数 / 指针事件数 / 已画帧数；最近 24 点
   的拖尾（越旧越暗）；光标十字（15×15，中心 5×5 白）。起点是 `(width/2, height*3/4)`。

判据（坐标可预测，因为注入是 dx=8 重复 N 次）：

| 断言 | 绿（`--send-mouse 8,0`） | 红证人（同 build 不注入） | 红证人（`--expect-no-mouse`，不注入） |
|---|---|---|---|
| guest 终态 | `thread-exit` | `process-exit` `0xaa`（170 = moves==0） | `thread-exit` |
| moves / frames | 12 / 12 | 未到判据 | 0 / 0 |
| cursor_x | `640 + 8*12 = 736` | — | — |
| 像素（从显存读回） | 十字中心白、`(cx+5,cy)` 黄、最新拖尾点 `(cx-8,cy)`、三行首块各自颜色 | — | 起点/面板位置都不是我们的颜色 |
| 共享页 | 另一个进程只读该页，逐字段核对后退出 0 | — | 同一进程核对 0/0 |

证据：

- `out/smoke-fb-green/frame.ppm` + `frame.png`（1280×800）、`frame-check.txt`：外部判读脚本
  `tools/fb_frame_check.py` 只依赖这一帧，自己算出 `cursor_x == width/2 + 8*moves == 736`、
  三行各 12 块、11 个拖尾点逐个像素颜色都对。`panel-zoom.png` / `cursor-zoom.png` 是放大图。
- `out/smoke-fb-red/frame.ppm` + `frame.png` + `frame-check.txt`（`--expect-blank`：整帧没有
  面板方块、没有任何光标像素）。
- `out/smoke-fb-nomouse-greenbuild/`：同一个 `root.bnd` 只去掉注入，`main_status=0xaa`。

命令：

    python3 tools/export_abi.py --zero ../zero --consumer device --output out/abi-device
    python3 tools/build.py --abi out/abi-device --packer ../zero/scripts/pack-root-bundle.py \
        --program fb-probe --cc gcc --output out/build-fb-panel
    python3 tools/build.py --abi out/abi-device --packer ../zero/scripts/pack-root-bundle.py \
        --program fb-probe --expect-no-mouse --cc gcc --output out/build-fb-panel-nomouse
    python3 tools/smoke.py --zero ../zero \
        --kernel ../zero/output/scaffold-results/debug/20261121T062524.664807Z-debug-445877/build-inputs \
        --firmware /usr/share/ovmf/OVMF.fd --build out/build-fb-panel \
        --output out/smoke-fb-green --send-mouse "8,0" --screendump frame.ppm
    python3 tools/fb_frame_check.py out/smoke-fb-green/frame.ppm --expect-moves 12
    python3 tools/fb_frame_check.py out/smoke-fb-red/frame.ppm --expect-blank

identity：kernel build-inputs `d6b668fa…`（`production-generic-vtd-deny-all`，仓库 commit
`e6714ee` clean，EFI `562dbda5…`）；`root.bnd` 绿 `40c3d99d…` / 红 `5b3241cb…`；child `3d32ade2…`
（482 B，只读统计页）。root `init.elf` 22 KB。

本切片发现的两条契约事实（不是 Kernel bug，写下来免得下一个人重踩）：

- **同一个 memory object 在同一 address space 里只能映射一次**（`memory_object_map_validate` →
  `memory_object_mapping_conflicts_unlocked` 返回 `-EBUSY`）。所以"把结果写进共享页再读回来"
  不能靠自己的第二个 VA，必须真的给另一个进程 —— 这就是 child 存在的唯一理由。
- **PIO grant 按字节记账，而 DISPI 寄存器是字宽访问**。`0x1CE` 长度 2 的窗口表达不了
  "在 `0x1CF` 读一个 16 位值"（offset 1 + width 2 越界），最小可用窗口是 `0x1CE` 长度 4
  （`0x1D0/0x1D1` 是宽度填充）。要收窄这条授权，得先给 PIO grant 加"按端口对齐的宽度"语义，
  那是 ABI 决定，本切片没有动。

未覆盖：显式设置显示模式（仍是固件选定的 1280×800）、按钮/滚轮、跨 direct-map 窗口边界的
BAR、以及"收窄到 2 字节的 DISPI 授权"（需要先定 PIO 宽度语义）。

## ONS-004-B2 交互式显存面板 fb-panel：一直运行、10Hz 重画、按键也进来

fb-probe 是**一次性探针**：断言跑到 `THREAD_EXIT` 就结束，窗口停在最后一帧，看起来像
"卡死不更新"。`fb-panel` 是同一条链路的交互版本：开窗口后永不退出，约 10Hz 重画一帧，
把实时状态用 8x16 点阵打到屏幕上，鼠标十字与拖尾继续跟着真实 PS/2 事件走。

程序在 `tests/fb_panel/src/main.c`（`--program fb-panel`），与 fb-probe 的差别只有三处：

1. **没有 guest 子进程**：不写统计页、不做断言，因此`child.bin`不存在，`root.bnd`也与
   fb-probe 不同（`test_fb_panel` 钉住这两点，漏掉 build.py 分支时会链接 init main 而构建仍绿）。
2. **键鼠同主**：PIO `0x60`/`0x64` + IRQ 1(键盘) + IRQ 12(指针) 两条 leaf，
   `ones_ps2_controller_init(..., KEYBOARD|POINTER)`；一次投递读干共用缓冲，按 AUX 位路由。
   键盘解析复用生产 `keyboard.c`/`decode.c`；解码器只分帧、不按白名单过滤（白名单在
   2026-11-2x 已删），所以任意 Set 2 码都会变成事件。键义由消费者决定：面板用
   `drivers/ps2/src/keymap.c` 把码映射成字符（见 ONS-004-B3）。
3. **10Hz 时间轴**：`CLOCK_MONOTONIC` 的绝对 deadline 做 tick，显示 `boot/init/up`、
   `frames/fps/miss`、`kbd scan/dn/up/raw`、`mse x/y/b/be/mv`、`irq kbd/mse/ack`、`trail/noev/busy`。
   绘制只碰脏区：擦上一帧的拖尾点与光标 17x17，清文字面板（352x160），再画 8 行字、
   24 点拖尾（绿通道 0x38→0xE0）、15x15 十字。

### 交互模式的验收（没有 exit code，只能看像素）

临时脚本（不提交）起 qemu + QMP，注入 `input-send-event rel`、`btn`、`send-key`，隔几秒
screendump 两张 PPM，再 quit。证据在 `out/fb-panel-evidence/`：

| 判据 | frame1 | frame2 |
|---|---|---|
| 文字可读 | 8 行 8x16 全部可读（1280x800x32） | 同 |
| `up / frames` | 4.7s / 47 | 10.2s / 109 |
| `kbd` | scan=23 ev=6 dn=3 up=3 | scan=1D ev=10 dn=5 up=5 |
| `mse` | x=0784 y=0672 b=0 be=0 mv=6 | x=0874 y=0660 b=0 be=2 mv=12 |
| `irq` | kbd=3 mse=6 ack=9 | kbd=6 mse=14 ack=20 |
| `trail` | 6 pts | 12 pts（12 个 3x3 点，绿 144→224） |
| 两帧差异 | — | 2757 像素，bbox (73,43)-(881,679) |

中间 3.5s 完全没有输入，帧数仍然从 47 走到 109 —— 自动重画不是靠输入触发的。

```
python3 tools/build.py --abi out/abi-device --packer ../zero/scripts/pack-root-bundle.py \
    --program fb-panel --cc gcc --output out/build-fb-panel-new
python3 /tmp/fb_panel_accept.py ../zero/output/scaffold-results/debug/<run>/build-inputs \
    out/build-fb-panel-new out/fb-panel-evidence
```

identity：kernel build-inputs `20261121T062524.664807Z-debug-445877`（`production-generic-vtd-deny-all`，
EFI `562dbda5…`），`root.bnd` `da56a575…`，`init.elf` `512e946b…`（22 KB）。
fb-probe 未改：同一 ABI 快照重建的 `root.bnd` 与绿证据 `40c3d99d…` **逐字节相同**，
所以 headless 行为不变；`python3 -m unittest discover -s tests` 35 个测试全绿。

### 两条本轮踩到的契约事实

- **`IRQ_WAIT` 超时之后不能立刻在同一个 slot 上重挂**：deadline 到期只
  `wait_operation_complete`，slot 上的 waiter 要等内核 reaper（空闲循环）跑过才摘
  （`resource_grant_irq.c` 的 `grant_irq_wait_deadline_expire` 注释就是这么写的）。
  第一次实现每 100ms 超时后立刻重挂，第二个 tick 就拿到 `-EBUSY`，面板在起点附近停住
  （实测 `main_status=0xb0` = 160 + 16，即 `fail(160 + 16)`）。正确形状是**两路 IRQ 轮换**：
  超时后换另一路阻塞一次，那次阻塞让 CPU 空闲、reaper 随手把上一路摘掉；delivery 路径先摘
  waiter 再唤醒，不需要轮换。面板把 `-EBUSY` 计成 `busy` 而不是失败。
- **`CLOCK_MONOTONIC` 的 0 点不是机器复位**：QEMU 的 HPET 主计数器在启用前不计数，
  所以 `ones_init` 入口读到的只有 ~0.21s，而 qemu 起到画面约 4.5s。"启动耗时"因此拆成
  `boot`（内核时钟源起点→入口，不等于固件墙钟）与 `init`（本程序入口→首帧，实测 0.116s）。

## ONS-004-B3 打字回显：Set 2 键义在消费者侧

面板原来只数键盘字节，`key_events` 涨了也看不出"按了什么"。现在最后一行是
`type ` + 最近键入的字符：退格删一个、Enter/Tab 落成空格、超过 42 列丢最旧的。

分层（这条边界比功能重要）：

| 层 | 位置 | 职责 |
|---|---|---|
| 控制器 | `controller.c` | i8042 字节、AUX 位路由 |
| 分帧 | `decode.c` | Set 2 make/release，输出**码**，不做键义 |
| 键义 | `drivers/ps2/src/keymap.c` | 码 + shift → ASCII；未声明码返回 0，不是错误 |
| 编辑 | `tests/fb_panel/src/main.c` | 文本缓冲与回显 |

键义不进驱动进程：换布局、换 HID usage、做多语言都在消费者侧换，不影响事件流。

`keymap.c` 的坑：Set 2 的字母/数字区**不是**连续码（1..6 是 0x16/0x1e/0x26/0x25/0x2e/0x36，
a..z 也散开），只能是显式表。第一版按"连续区间"写，host 表驱动一跑就全红。

验收：

- `tests/test_ps2_keymap.py`：host 编译 `keymap.c`，逐条断言 26 字母（大小写）、10 数字与
  上档符号、控制键、标点，以及修饰键/未声明码必须不产出。
  红证人：把 `{0x1c,'a','A'}` 改成 `'b'` → `FAIL code=0x1c ... got=98 wanted=97`，还原即绿。
- 真机：headless QEMU + QMP 注入 `o,n,e,s,space,1,a,bksp,shift+1`，
  screendump 读到 `type ones 1!` —— 退格与 shift 都真的走了同一条链路。

### 顺带查出：framebuffer MMIO grant 从 2026-11-28 起是坏的

跑面板时 `create_grant(MMIO, BAR0)` 直接 `-EPERM`，面板退出码 `0x79`。根因不在面板：
`resource_grant_create()` 的 protected 检查（zero `10be1bd`）把
`DIRECT_MAP_ALIAS` 也算进 mask，而那条区间是 `[0, direct_map_phys_limit)` 的整段别名窗口
（本次 64GB），连 PCI MMIO hole 一起盖住 —— 所有设备 BAR 都在里面，于是**任何** MMIO
grant 都被拒。修法：mask 只留 RAM/BUDDY/KERNEL/FIRMWARE（逐条登记已覆盖"同一段内存不得
有两个可写持有者"），红证人 `mmio_direct_map_alias_test`。没有 gate 跑面板，所以它绿了
一整周没人发现。

### 配置空间窗口 authority 换成固件窗口（2026-12-06）

`PCI_WINDOW_OPEN` 不再要求 catalog：ECAM 由固件描述，窗口的 authority 是 bootstrap 里的
`FIRMWARE_WINDOW`（`RIGHT_DESCRIBE`），窗口生命周期绑在这枚 cap 上。fb_panel / fb_probe 因此
不再 `CATALOG_OPEN`，直接拿 FWMW handle 打开窗口；fb_panel 的其余链路（ECAM 枚举、BAR0、
MMIO grant、PS/2 PIO/IRQ）没动。

`tests/pci_window_probe` 随该 lane 退役（它的主体是 publish/claim/propose/commit/revoke）。
**覆盖缺口**：多窗口冲突、2 MiB 块冲突回滚、authority 关闭即吊销这三条子用例当前没有
可执行证人；窗口 open/describe/map/unmap 仍由 fb_probe 覆盖。补齐时直接在 fb_probe 里加，
不要再为 catalog 语义重新造一个探针。

### 运行期加载 M1b：成员字节来自 bundle 尾部（2026-12-06）

旧的子进程装载是 `objcopy -O binary` → `child_image.h` → root `.rodata` 里的扁平数组：
每个 child 有 4096 字节硬上限（`image exceeds probe budget`），而且这些字节要跟 root 的
128 KiB 映射预算抢位置。真库（`libos-terminal` 的 `.text` 就是 709 KiB 起）进不来。

现在 producer（`tools/build.py :: bundle_tail`）把成员 ELF 放进 bundle 的 opaque tail，
并写一份 ones 自己定义的目录 + 32 字节 trailer（`ZONETAIL` + tail_size + count + crc32）。
root 用 `ones_bundle_find()` 按名字取成员：读 trailer → 反推 tail 起点 → 校验 magic/count/crc
→ 取 offset/size。内核不认识这些字节，只把 bundle 映射进 root，`bundle_address`/`bundle_bytes`
本来就在 bootstrap facts 里。

装载方是 `runtime/src/elf_loader.c`：`elf_plan()` 纯校验（ELF64/ET_EXEC/段不重叠/W^X/entry
落在 RX 的 file-backed 字节里，`p_memsz` 按页向上取整），`elf_load()` 逐段 create → 临时映射写
字节 → unmap → 封 `NO_WRITE`（可执行段再封 `EXEC_FINAL`，内核要求）→ `MAP_INTO_PROCESS`。

一起删掉的东西：`objcopy -O binary`、`*_image.h` 生成、4096 字节预算、`tests/device_claim_probe`
（设备 lane 的最后消费者，随 lane 退役；`--program device-claim` 也从 build.py 摘掉）。

判据：`tests/test_bundle_member.py` 7 条（正例 / 名字缺失 / trailer magic 坏 / CRC 不符 /
成员越界 / count 不符 / bundle 比 trailer 还小 / 伪造 CRC）。红证人：CRC 比较改成恒真 →
`FAIL forged crc accepted=0 wanted=1`。

读数（`out/m1b-*`）：`child.elf` 9648 B、`client.elf` 5152 B、`tail.bin` 14880 B、
`root.bnd` 129120 B；root 段仍在 128 KiB 映射预算内。smoke 全绿：ps2-probe（键+指针）、
child-wait、ipc-probe、fb-probe、initial 均 rc=0；ones 单测 38 项 OK。

**未覆盖**：ET_DYN / `R_X86_64_RELATIVE`（M2，同样在用户态做）；成员签名（信任=bundle 启动权）；
unload（模块生命周期 = 进程生命周期）。

### M1c：真第三方库（libos-terminal）装进 ring 3

`tests/module_probe` + `tools/build.py --program module-probe --module-lib <libos_terminal.a>`：
成员 `module` 是一个真的 ET_EXEC，源码是 `stub.c` + 库，链接脚本 `module.ld` 把它切成
两段——`.text`/`.rodata` 一段 RX、`.data`/`.bss` 一段 RW，没有 W+X。root 从 bundle 尾部
取出这些字节，`elf_load()` 建对象、写字节、封写、映射，起线程等它退出。

实测（生产 EFI、TCG；`--features ab_glyph` 构建）：成员 384,624 B，RX 171 KB、RW 176 KB，
bundle 389,544 B。模块在 ring 3 跑起来、调库的 `terminal_rows(0)` 返回 0，退出码 0x5a，
root 侧 `PROCESS_WAIT` 拿到 `reason=NORMAL`，root 主线程 thread-exit 收尾。
（中途拿 6.8 MB bss 的变体试过：那段跨过 2 MiB，正好压到内核的大页映射路径。）

顺带撞掉一条假上限：`elf_plan()` 原来有 `memsz > image_bytes * 16` 的"大一个数量级"启发式，
真库的 6.8 MB bss 撞上它。物理边界（`memsz >= filesz`、每段/总映射上限、配额 charge）都在，
这条启发式只是替真正的越界判据遮丑，已删。

未闭合：`-DMODULE_CALL_LIBRARY` 真调 `terminal_new()` 时库自己在分配路径上 `ud2`
（`-Cpanic=immediate-abort`），fault 现场是 `terminal_new` 内 `call *MALLOC` 后 `test/jne`
的失败分支 → 库拿到 null 分配或 Layout 溢出。下一步：给模块一个真正按 Layout 对齐的
allocator（现在只是 16 字节对齐的碰撞分配器），或先确认库对 `MALLOC` 的调用约定。

### 用户态分配器（ones/runtime/src/alloc.c）

内核只做物理资源仲裁：给了就是真的给了。所以分配器不做预留、不 overcommit、不等
oom_killer——每块内存背后都是 `MEMORY_CREATE` + `MEMORY_MAP` 真的 charge 过的页，
要不到就返回 NULL。策略都在这一层：

- 16 B..64 KiB 十三个大小类，free 按类挂回链表复用（库反复改尺寸不会吃光 chunk）；
- 每个 chunk 1 MiB，不够再向内核要；>64 KiB 或要求 >16 对齐的走单独对象；
- 大块 free 时 `MEMORY_UNMAP` + `CAP_CLOSE`，页真的还给内核；小块留在 chunk 里复用；
- 软上限 64 MiB（`ones_alloc_set_limit`），超了返回 NULL，响亮而不是静默；
- 计数器：requested / committed / in_use / peak_in_use / chunks；
- 低地址指针（不是我们发的）直接忽略，不读头、不崩。

M1c 的进展现状：模块装载、ring 3 执行、`terminal_new` 的参数顺序都已经实测确认
（`objdump` 里 `mov %rdx,MALLOC` / `mov %rcx,FREE`，再用"哪个槽位被调用"探针验证过：
整数参数是 `(display, font_buffer, malloc, free)`，`font_size` 走 xmm0）。字体字节用
`.incbin` 随模块进 RX 段。剩下的卡点：`terminal_new` 内部会走到一个 `ud2`，而
`-Cpanic=immediate-abort` 让 panic 不带任何消息；我们自己的分配器在两个测试里都
没有返回过 NULL（诊断出口一次都没亮），所以不能断定是分配失败——更可能是库内部的
容量/断言 panic。下一步把它放到 host 上跑（有 panic 消息和 gdb），别在 guest 里猜。

### M1c 调试记录：panic 消息通道与两个真 bug

库的源码里有两条关键事实：`#[global_allocator]` 把**所有** Rust 分配（Box/Vec）都接到
`MALLOC` 上，而且 `alloc()` 只传 size、丢掉 `Layout.align`；`#[panic_handler]` 是 `loop {}`，
但这个构建用 `-Cpanic=immediate-abort`，panic 直接变 `ud2`，**一条消息都不留**。

为了不当瞎子，给库打了个调试补丁：panic handler 把 `info.message()` 格式化进静态缓冲，
再调 `ones_panic_sink(bytes, len)`；我们的实现把消息前 6 个字符 + 长度编进进程退出码
（guest 里没有 printf，这是最便宜的一手）。第一次就抓到：

    panic len=25  "attemp..."  → attempt to divide by zero

对应的错误是字体：原来塞给它的 `SourceCodePro.otf` 解析不出度量，字号算出来是 0。
换成库自带的 `FiraCodeNotoSans.woff2` + `swash`/`woff2` 默认特性之后，这条 panic 消失。

顺带修掉自己分配器的一个真 bug：大块 `free` 时先 `MEMORY_UNMAP` 再写 header 的 magic，
写完就踩在已经不在的页上（#PF，fault_address 落在 0x104ad010 那种堆地址）。现在先抹标记
再解映射。

当前卡点：分配器在某个请求上返回 NULL（退出码 0xf73c = 请求量低 12 位 0x73c），
而 `stats.committed` 的读数看起来不合理。下一步是量清楚分配流量（次数/峰值/请求分布），
别再靠猜。guest 一轮 ~40 秒且只能看到一个数字，量测量建议挪到 host 上做。

### host 侧对拍：把库和分配器分开量

`tests/module_probe/host/` 下是三份东西：`hostcheck.c`（库 + 系统 malloc）、
`driver.c`（库 + 我们的分配器）、`shim.c`（用 mmap 模拟 MEMORY_CREATE/MAP/UNMAP）。
构建：

    cargo build --release --target x86_64-unknown-linux-gnu   # 库的 host 版
    cc -O1 -g -I. driver.c alloc_host.c shim.c libos_terminal.a -o hostalloc -lm

结果（320x200、FiraCode woff2、字号 16）：

    hostcheck（系统 malloc）: rows=7 allocs=23870 frees=23261 peak=7.5 MB biggest=4,016,760
    hostalloc（我们的分配器）: rows=7 committed=7.2 MB in_use=5.3 MB peak=6.9 MB chunks=14

两条结论：库本身没问题；我们的分配器在 host 上也对。期间抓到分配器一个真 bug——
大块的"头"和"尾巴"标记在 ptr-48/ptr-16 上重叠，尾巴盖掉了 `map_len`，free 时减掉一个
垃圾值把 `committed` 打成天文数字，于是软上限误触发、MALLOC 返回 NULL，库报
`memory allocation of 2008380 bytes failed`。现在元数据是 ptr-32（句柄/字节数）+ ptr-16
（magic/map_len），两段不再重叠。

guest 侧还有最后一个坎：`woff2::decode::convert_woff2_to_ttf` 里往 `base+index` 写的时候
`base` 约等于 0（fault_address=0x50），只在 bare-metal target 的构建上复现，host 不复现。
下一步要么拿 qemu gdb 停在那条 rip 上看寄存器，要么对比 target JSON 的 codegen 选项。

### M1c 打通：真库在 ring 3 里渲染出字形

最后一个坎是 ABI：`objdump -dr` 对拍两份 `.a`（host 与 bare-metal）发现，
`terminal_new` 里 `MALLOC := rcx` 在 host 上成立，bare-metal 上却是 `MALLOC := r8`、
`FREE := r9`——也就是 bare-metal target 把 `font_size: f32` 放在了**整数寄存器**里，
而不是 xmm0。于是正确调用是：

    terminal_new(display, font_buffer, font_buffer_size, font_size_bits, malloc, free)
                 rdi       rsi           rdx               rcx              r8      r9

`font_size_bits` 用 `union { float; uint32_t; }` 取 16.0f 的位模式（0x41800000）。
之前一直"分配失败/除零"，是因为这个槽位传了 0 或指针，库按位解释成 2e-44 的字号。

现在的证据链（生产 EFI、TCG、`--features ab_glyph`、DejaVuSansMono.ttf，模块 590 KB：RX 177 KB、RW 629 KB 内存）：
模块从 bundle 尾部取出、`elf_load` 建对象/封写/映射、ring 3 起线程、库建出终端、
喂 `ones: third-party terminal, ring 3`、`terminal_flush` 画进 320x200 缓冲区、
非背景像素 > 0 → 退出码 0x5a → root `PROCESS_WAIT` 拿到 NORMAL → root thread-exit。
`tools/smoke.py` 整体 PASS（envelope `reason=root-main-thread-exit`）。

分配器这轮的账：host 上同一份库 23,870 次分配、峰值 7.5 MB、单笔最大 3.8 MB；
用我们的分配器时 committed 7.2 MB、峰值 6.9 MB、14 个 chunk。guest 侧的软上限先按
256 MiB 放开，等有真实消费者再谈默认值。

### M1c 收尾：真库的终端画到真实显存上

`tests/module_probe` 现在把整条链走完：root 用固件窗口 → ECAM → Bochs VGA BAR0 →
MMIO 授权把显存映射进来（VA 0x60000000），再建一个 640x400x4 的内存对象，同时映射给
自己和模块（模块 VA 0x30000000）；线程入口参数只传"画布地址 + 宽高"，模块不认识设备。
模块在 ring 3 里用 os-terminal 渲染，退出码 0x5a；root 等它退出后把画布 1:1 贴到显存。

生产 EFI + TCG + 截屏实测（`tools/smoke.py --screendump`）：

    画布区（0,0)-(640,400)：背景 (21,21,21) 253,504 像素，前景 2,496 像素，
                             64 种采样颜色；画布外区域纯黑、只有一个颜色
    截图里能直接读出字形（ASCII 预览可辨认 "ones: ..."）

这条链同时说明了 authority 的分配：显存授权只在 root 手里，模块拿到的只是一块普通
可写内存；以后要把它换成"模块自己持有一个窗口授权"才是真正的服务化，现在不做。

## 2026-12-27 原生 Gen9 iGPU：EDID / modeset / 自有 surface flip 事件

本轮把 `drivers/igfx/src/gen9/` 做成 Gen9 子目录：`igfx_gen9_{display,opregion,vbt,pci}`
由 common 迁入，新增 `igfx_gen9_modeset.{h,c}`、`igfx_gen9_edid.{h,c}` 与
`igfx_gen9_edid_tables.h`（DMT/VIC/standard timing 表）、`igfx_gen9_surface.{h,c}`；
`igfx_mmio` 保持 common。全部显示控制经用户态 BAR MMIO + resource grant 完成，Kernel
无显示专用接口。

- EDID：GMBUS 读 2 个 128B block，解析 DTD、standard/established timing、CTA SVD，
  range limits 过滤与 preferred/最接近 60Hz 选择；`tests/test_igfx_edid.py` 在 host
  覆盖解码、查表、去重、极性、range 过滤与校验失败。
- 自有 surface：`test_igfx_surface.py` 覆盖池区间、对齐、连续 GTT 与释放复用；
  pool 只覆盖 firmware 留下并由 `display_open()` 校验过连续性的两块 surface 槽
  （`0..(surface_b>>12)+fb_pages`），TOLUD 封顶，不信任整张 GTT 表。真机复现并修复
  stolen 顶部 1MiB（`0xdb700000` 起）GTT valid 但不可写的空洞：旧的 `0xfd2000`
  起点让第二块 surface 跨入该空洞，1080p 底部出现黑块；收紧池后满屏。
- 真机实测（i5-6500 / HD 530 `8086:1912`，AOC 24B2W1，冷启动；`/srv/dhcpboot/zero.efi`
  sha256 `2da5bcbee20bf3af6efeb58480e819641b24ce7eec8a84853711db2027e78b03`，bundle
  `out/igfx-flip-events-fixed-20261226/root.bnd` sha256
  `9084a69e697fc4e718b49c642ab4567f03b8a1e24dd1a6e05ff44bb01dad86a0`）：
  - 串口交互切 13 个模式（1080p 到 720x400 降序）全部返回 `ret=0`。
  - 1080p 双自有 surface：`pool start=0x0000 end=0x0fd2`，A `gtt=0x0 phys=0xd9800000
    pages=2025`，B `gtt=0x7e9000 phys=0xd9fe9000 pages=2025`；`a_bad=none b_bad=none`；
    write-test `before=0x000000ff after=0x11223344`；6 次 flip 全部 `poll=1`，
    `vblank-event ret=0`，`main_status=0`；屏幕满屏蓝。
    日志：`../zero/.scratch/igfx-flip-events-fixed-20261226.log`。
- host 全量 `python3 -m unittest discover -s tests`：39 tests OK（含新增 EDID/surface）。
- PIO 迁到 x86_64 arch-private 编号后，当前工作树 bundle 重建为
  `out/igfx-flip-events-syscall-arch-final-20261227/root.bnd`（sha256 `5fcbd88a...`），
  对应新内核 `/srv/dhcpboot/zero.efi` 为
  `out/obj/debug/x86_64-gcc-production-generic-external-root/zero.efi`（sha256
  `0d798c89...`）。两者已配套在真机跑通两次：
  - `ESC r` 热重启 1024x768（日志
    `../zero/.scratch/igfx-flip-events-syscall-arch-final2-20261227.log`）：firmware
    给 1024x768（pool `0..0x0600`，A/B 各 768 页），`scan none`、write-test 通过，
    6 次 flip 全部 `poll=1`、`vblank-event ret=0`、`main_status=0`。
  - WOL 冷启动 1080p（日志
    `../zero/.scratch/igfx-flip-events-syscall-arch-cold-20261227.log`）：firmware
    给 1920x1080（pitch 7680，timing px=148500），pool `0x0000..0x0fd2`；A
    `gtt=0x0 phys=0xd9800000 pages=2025`，B `gtt=0x7e9000 phys=0xd9fe9000 pages=2025`；
    `a_bad=none b_bad=none`，write-test `0xff -> 0x11223344`；6 次 flip 全部 `poll=1`
    （frame `1363→1378`、flip `15→20`、SURFLIVE 在 `0x20`/`0x7e9020` 间切换），6 次
    `vblank-event ret=0`，`main_status=0`。
- 未覆盖：HPD/热插拔、DP/eDP link training、MSI/MSI-X（flip/vblank 仍为 MMIO 轮询）、
  multi-plane/cursor、gamma/LUT、HDMI audio、非 firmware 两槽的 device-visible surface
  分配；Gen9 ID 表外设备继续 fail-closed。

## xHCI 控制器核心（userspace host 切片）

新增 `drivers/usb/xhci/src/xhci.h` 与 `drivers/usb/xhci/src/xhci_controller.c`，只放 xHCI
driver 的纯逻辑：capability 读取/校验、DMA 角色页检查（含 scratchpad ≤16 与 DCBAA
pointer array）、有界 CNR/halt/HCRST reset、CONFIG/DCBAA/CRCR/ERST/ERDP/IMAN 编程、
start/stop、No-Op command 提交、event ring 消费和 link/cycle wrap。MMIO、时钟和
DMA 页全部由调用者注入；模块不调用 syscall、不接触真实 BAR，也不进入 Zero 内核
production closure。

`tests/test_xhci_controller.py` 用 fake MMIO 在 GCC/Clang + UBSan 下运行同一状态机，
覆盖 CNR/HCH/HCRST timeout、HCE、start/stop timeout、scratchpad 角色集合错配、ring
255+1 wrap、事件 cycle 过滤、ERDP 更新与 pending command 记账。

本轮继续补上前一阶段缺口：通用 command 提交与有界 event wait、root port PORTSC
查询和有界 reset（PR/PED/PRC 回读）、Enable Slot、Input Context/Slot/EP0 Context
填写与 Address Device（仅接受 32-byte context；CSZ!=0 fail closed），以及 EP0
control transfer（Setup/Data/Status TRB、方向规则、IOC 在 Status Stage、doorbell
slot1 EP0、Transfer Event slot/endpoint/status 校验，Success/Short Packet 视为成功，
Stall 映射 STALL）。EP0 ring 的 link TRB 更新与 wrap 也有了测试。

反向验证：去掉 CSZ 检查会让 `test_read_caps` 的断言失败；把 Status Stage 方向固定
为 OUT 会让 `test_control_transfer` 的断言失败；两处均已还原并核对 SHA。

本轮继续补上 HID 设备的最小配置和报告路径（仍为 host fake MMIO）：

- `ones_xhci_configure_hid_ep1`：提交 Configure Endpoint（Input Control `A0|A3`，
  Slot Context `Context Entries=3`，DCI3 EP1 IN Endpoint Context，EP1 ring 的 Link
  TRB/DCS），按 speed 换算 interrupt Interval（HS=`bInterval-1`，FS/LS=
  `floor(log2(bInterval))+3`），拒绝 EP1 以外的端点、packet >64、非法 interval 和
  USB3 speed。
- `ones_xhci_ep1_interrupt_in`：EP1 Normal TRB（IOC）、DCI3 doorbell 3、Transfer
  Event 的 slot/endpoint/TRB 指针校验，admission depth 1；report 写入
  `ONES_XHCI_ROLE_EP1_REPORT` 页，length 限制 1..64；Success/Short Packet 成功，
  Stall/其他错误分别映射。
- Full-Speed EP0 初始 Max Packet 改为 64（读取 device descriptor 后按真实
  `bMaxPacketSize0` 走 Evaluate Context 的路径尚未实现）。

反向验证：把 HS interval 改成未减 1，`test_configure_ep1` 的 `ep1[0] == 9<<16`
断言失败；把 EP1 doorbell 值误写成 EP0 DCI1，`test_ep1_report` 的 transfer event
断言失败；两处均已还原并核对 SHA。

本轮增加 USB 描述符读取层 `drivers/usb/xhci/src/xhci_desc.{h,c}`：

- 只接受 18-byte Device Descriptor，校验 `bMaxPacketSize0` ∈ {8,16,32,64} 和
  `bNumConfigurations != 0`。
- 解析 Configuration Descriptor blob 时只读取 `wTotalLength` 范围；零长度/截断
  descriptor、越界、缺少 endpoint/report、多于一个 HID interface 均 fail closed。
- 只接受 boot HID interface（class 3、subclass 1、protocol 1/2）上的 EP1 interrupt
  IN（地址 0x81）、`wMaxPacketSize` 1..64、非零 `bInterval` 和 Report Descriptor
  length；输出 Configuration Value/interface/endpoint 供后续 SET_CONFIGURATION
  与 Report Descriptor 请求使用。
- 反向验证：把 `max_packet > 64` 放宽为 `> 128` 后 `test_usb_descriptors` 断言失败，
  已还原。同文件还新增 boot keyboard（8-byte：modifiers/6 keys/保留字节为 0）和 boot
  mouse（3-byte：buttons 1..3 位、signed dx/dy）解析，长度/保留位错误 fail closed。

本轮再补 Evaluate Context 与常用控制请求包装：`ones_xhci_set_ep0_max_packet` 用
A1 只更新 EP0 Context（按 current speed 校验 8/16/32/64/512 合法组合），成功后更新
`ep0_max_packet`；`ones_xhci_get_descriptor`、`set_configuration`、`set_hid_idle`、
`set_hid_protocol` 走既有 EP0 control transfer 路径，测试校验 Setup Stage 的
bmRequestType/bRequest/wValue/wIndex/wLength 与方向字段。

本轮还新增 `drivers/usb/xhci/src/xhci_enum.c` 的 `ones_xhci_enumerate_hid`：在同一
fake MMIO 路径上完成 device descriptor 读取与校验、必要时 Evaluate Context 校正
EP0 MPS、读取完整 configuration descriptor、SET_CONFIGURATION、SET_PROTOCOL(boot)、
SET_IDLE、读取 Report Descriptor（只取回字节，不解析内容）并 Configure Endpoint EP1
IN。host fake 增加自动响应 GET_DESCRIPTOR 与 report 阶段检查；测试校验输出 descriptor
字段、EP1 ready、Evaluate/Configure 命令顺序及抓取到的 descriptor 数据。`xhci_enum.c`
还提供 `ones_xhci_read_boot_keyboard`/`read_boot_mouse`，在同一 host 路径上通过 EP1
读取 report 并解码。仍未接真实 BAR/DMA/IOVA/IRQ 或 guest 硬件路径；Report Descriptor
内容解析和真实设备枚举仍未实现。


## xHCI USB HID 首条真实 userspace 链路

Zero 侧新增 area `0x0f` 的窄 `device_lease`（见 Zero `doc/roadmap/device-lease.md`）后，
`tests/xhci_probe/src/main.c` 作为首个 userspace consumer 接入现有 `drivers/usb/xhci`：

- 从 FWMW/ECAM 找 `qemu-xhci`（`1b36:000d`，class `0c/03/30`）和 BAR0；
- `LEASE_OPEN` 取得 VT-d allowing domain，`DMA_ROLE` 建立 10 个 4 KiB role 页并返回
  memory cap + low 4 GiB IOVA，`ALLOW → MSIX_ROUTE → BAR0 0x0000..0x2fff MMIO grant → ARM`；
- 控制器完成 reset/port/slot/Address Device/descriptor/HID 枚举，EP1 收到 QMP 注入的 `a`
  boot keyboard report（HID usage `0x04`）。

实际证据（Kernel `production-vtd-deny-all` build-inputs
`20270101T100632.973679Z-debug-524692`，QEMU TCG/SMP1，`--xhci` + `--send-keys a --send-key-interval 1 --send-key-limit 20`）：

- `out/smoke-xhci-final/receipt/com2.log`：
  `xhci-hid: start` / `pci bar0=000081010000` / `enumerated slot=1 proto=1` /
  `PASS key=04 mod=00` / `xhci-hid: done`；runner exit 0，root `thread-exit`。
  后续接入 `drivers/usb/hid/src/boot_keyboard.c` 后同一路径记录
  `press usage=04 char='a'` / `release usage=04` / `PASS usage=04`，证明 press/release
  状态差分与 US 布局 ASCII 映射在 guest 内实际运行。随后通过独立 client 进程
  （endpoint receive cap）验证同一 press/release，`com2.log` 出现 `xhci-hid: client PASS`。
- 不注入按键的同一构建：`out/smoke-xhci-nokey/receipt/com2.log` 记录
  `enumerated slot=1 proto=1`、`fail 139`，`main_source=process-exit`、
  `main_status=0x8b`，runner exit 1；证明 report 不是伪造成功。
- `make run-unittest`（Zero host）74/74；`production-vtd-deny-all-smoke` 通过。

当前边界：MSI-X handler 只承接投递，driver 通过 event ring 轮询；尚无 public
interrupt-event/waitset 语义和真机验证。Zero 进程 finalizer 已补 device lease 异常退出
回收；无按键失败路径（process-exit 139）实测不挂死。下一步把 report 接入 input
broker/消费者。

PS/2 事件码空间迁移（2027-01-01）：新增 `drivers/ps2/src/keymap_set2_to_hid.{h,c}`，
`keyboard.c` 在 emit 前把 Set 2 make code 转成 HID usage（`a` 0x1c → 0x04），
消费者 `keymap.c`/`fb_panel` 改用 HID usage 的 ASCII 与 shift 表；`ps2_probe` 的期望码
随之改成 0x04。`test_ps2_keyboard`、`test_ps2_keymap` 与全部 41 个 ones unittest 通过；
QEMU ps2-probe（按键 a + `--send-mouse 8,0`）端到端仍以
`main_source=thread-exit` / runner exit 0 收尾。

2027-01-01 续：xHCI event 等待接入 Zero 新增 `DEVICE_LEASE WAIT_IRQ`（area 0x0f op 0x06）。
lease MSI-X handler 更新单调中断序号并唤醒等待者；`ones_xhci_wait_event` 通过
`config.wait_irq` 阻塞等待（保留 host harness 为空回调的旧路径）。QEMU
`qemu-xhci` + `usb-kbd` 实测仍为 `press usage=04 char='a'` / `release usage=04` /
`client PASS` / `done`，runner exit 0。内核 host unittest 74/74 与
`production-vtd-deny-all-smoke` 通过。

2027-01-01 再续：新增最小 input broker 进程（`tests/xhci_probe/src/broker.c`）：
从 xHCI driver endpoint 收 HID usage 事件，维护 pressed 状态，fanout 到两个独立
client endpoint；源关闭时给仍按下的键补发 synthesized release。root 建三段
endpoint（driver→broker→2 clients）并把 client 进程扩为两个。QEMU 实测
`xhci-hid: broker+2 clients PASS` / `done`，runner exit 0；ones 既有 41 个 unittest 仍通过。

2027-01-01 再再续：把 broker 的 pressed 状态与源关闭补发逻辑抽到设备无关
`drivers/input/src/input_broker.{h,c}`，并新增 24 字节归一化事件记录
`drivers/input/src/input_event.h`（与既有 `ones_ps2_event_t` 布局兼容）。xHCI probe
的 driver/client/broker 全部改用该事件记录，broker 进程实际调用通用核心；
QEMU 实测仍为 `broker+2 clients PASS` / `done`，runner exit 0，ones 41 个 unittest 通过。

2027-01-01 再再再续：`drivers/ps2/src/event.h` 改为复用 `drivers/input/src/input_event.h`
的 `ones_input_event_t`（`ones_ps2_event_t` 保留为 typedef 兼容名）；PS/2 键盘/指针事件
与 xHCI HID 事件现在共享同一条 24 字节线格式定义。ones 41 个 unittest 与 ps2-probe 构建通过。

2027-01-01 鼠标切片：xHCI probe 在 protocol=2 时走 `ones_xhci_read_boot_mouse`，把
boot mouse report 归一化成 `ONES_INPUT_EVENT_KIND_POINTER` 事件（dx/dy/buttons）经
同一 broker 状态核心 fanout 到两个 client；client 按 `expected_kind`/`expected_dx`
核对真实位移。`tools/smoke.py --xhci-device mouse --send-mouse 8,0` + Zero runner
`ZERO_PRODUCTION_XHCI=mouse`（qemu-xhci + usb-mouse）实测：
`proto=2` / `pointer dx=8 dy=0 buttons=00` / `PASS pointer dx=8` /
`broker+2 clients PASS` / `done`，runner exit 0。键盘路径回归同样 PASS。

2027-01-01 消费者切片：broker 下游 client 现在可作为文本消费者：client 0 拿到 root
映射的共享页，按 `ones_hid_keymap_ascii` + shift 状态把按下的键映射成字符写回；
root 在 client 退出后读回并记录 `xhci-hid: consumer text='A'`。QEMU 注入 `shift,a`
实测 `press usage=e1` / `press usage=04 char='A'` / `release usage=04` /
`consumer text='A'` / `broker+2 clients PASS` / `done`，runner exit 0；鼠标路径回归同样 PASS。


2027-01-01 真机 xHCI / 双设备 monitor 切片：xHCI 发现改为扫描 class `0c/03/30` 的 PCI function（不再只匹配 QEMU `1b36:000d`），驱动 core 支持两个 device slot/上下文页并新增 Disable Slot 跳过非 HID；新增 `xhci-monitor`（`ONES_XHCI_MONITOR`）扫描所有 root port、枚举最多两个 HID、同时提交 EP1 interrupt IN 并按 event slot/TRB 分发，串口持续输出 `kbdstate` / `mousestate` 变化，同时写 COM1/COM2；启动时输出 PCI location、vendor id 和 caps（hccparams1/hcsparams2/dboff/rtsoff/scratchpad）。
QEMU `qemu-xhci` + `usb-kbd` + `usb-mouse`（`ZERO_PRODUCTION_XHCI=both`）实测：`enumerated slot=1 proto=1 port=5`、`enumerated slot=2 proto=2 port=6`、`monitor ready`；QMP `shift,a` 输出 `kbdstate mod=02 keys=04,...` 等状态变化，鼠标注入 `5,0` 输出 `mousestate dx=5 dy=0 buttons=00`。ones 41 个 unittest、xHCI controller host 回归与 xhci-probe 构建通过。


2027-01-01 真机 HID + MSI 切片：在真机（Intel Q270 xHCI `8086:a2af`，仅 MSI
capability、无 MSI-X）上枚举 port 7/keyboard `1a2c:212a` 与 port 8/mouse
`1c4f:0034`，实测 `kbdstate` / `mousestate` / 滚轮与按键按钮；修复了真机
scratchpad 计数解析（34 页，高低位交换）、最大 slot 配置、port reset 清 PRC
时误清 PED、复合键盘 HID 接口选择、boot mouse 4 字节滚轮报告和 DBOFF 0x3000
MMIO 窗口。Zero 侧 `MSIX_ROUTE` 已支持 MSI-X → 单 vector MSI fallback，真机
经 MSI 中断收到鼠标事件；ones 41 个 unittest、Zero 74/74 host unittest、
QEMU xHCI keyboard/mouse 回归通过。真机验证使用临时 iGPU pass-through /
RMRR-bypass 诊断内核；生产树已恢复 fail-closed，正式真机启动待 iGPU
allowing domain（2a）完成。
