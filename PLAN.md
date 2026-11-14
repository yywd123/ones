# ones 推进计划

这是ones的唯一推进顺序。ID稳定、可重排、不可重编号；每项必须先满足门禁再进入下一项。计划只记录ones职责，Zero中的Kernel设计仍以Zero的文档为准。

## 当前事实

- `ONS-001`：已完成首个窄切片。真实路径是：Zero公开头 snapshot -> ones init ELF -> Zero root bundle importer -> QEMU TCG SMP1 -> `root-main-thread-exit`，结果已保存于 `out/smoke/`。
- 该结果证明启动和时钟消费，不证明稳定ABI、完整用户态运行时、驱动隔离或Doom可运行。
- ONS-001既有联合证据来自当时的Zero工作树，只绑定 `out/smoke/manifest.json` 中记录的Kernel EFI、bundle、runner和firmware摘要；不能追认成后续commit的验证。
- Zero已另行提交并push存档；ones尚无提交。开始goal时重新检查两仓status和HEAD，不从本计划推断实时状态。
- 本轮进度与证据见`doc/progress.md`：ONS-002-B已有GCC/Clang guest支持性证据及错误预期断言，但缺独立public completion与异常退出证人，不标完整PASS；ONS-003-D已在guest接上PS/2控制器（claim 0x60/0x64+IRQ1、host状态机、IRQ投递读数，见`doc/progress.md` ONS-003-D/E/F），仍未做有界按键事件流与input dispatcher。ONS-002-A/003-A/004-A调查为部分完成。
- `ONS-002-C`已有父/子endpoint请求回复、无权请求、owner-death terminal state及带WAIT的receive返回`EOBJCLOSED`证人，GCC/Clang消费者与反向断言均有证据；尚未先观察waiter登记，不能称已证明阻塞后唤醒。仍缺正式runtime封装、最终资源回收和public completion，不标整体完成。
- `ONS-003-A`的 COM2 claim 窄切片已由 `device-claim` 在 guest 完成：catalog/scan 找到 locator、INERT child、profile/proposal/receipt/commit、child 通过安装的 PIO cap 写 0x2f8，control revoke 到 TERMINAL_RELEASED；负例（缺 `INSTALL_CAPABILITY`、错 `view_resource_key`）分别命中 process-exit 201/202。证据见 `doc/progress.md`。这不是完整 `ONS-003-A`：Bochs/display 未做（PS/2 的 claim 与 IRQ 投递已另行完成），host uACPI 原型仍不代表 guest publication。

## 顺序

主顺序仍为ONS-002 → ONS-003 → ONS-004 → ONS-005 → ONS-006。ONS-007为已有架构要求的firmware迁移支线：在ONS-002之后先调查接口缺口；ONS-003的PS/2硬件接线遇到firmware交付缺口时引用ONS-007，不靠硬编码绕开。host解析不依赖迁移完成。模块各自拥有src，不使用顶层统一src。

### 当前确认顺序（仅设计，不授权实现）

迁移欠账扫描以Zero `c41766bd1ddbb99d0c44ff15edbe912cfb72411e`为源码基线；不把源码调查当新运行证据。以下是讨论顺序，不是新增工程依赖：

1. `ONS-007-A-MCFG`：先确认Kernel-owned typed ECAM事实的最小切片，细节候选见`doc/firmware-service-audit.md`。依赖当前PCI/table调用链调查，不依赖ones服务已完成。门禁：存储owner、启动时序、验证/发布点、失败与fallback语义可逐条审查，按Zero规则完成适用独立复审与维护者确认；实现仍未激活。必须先红（未来执行）：畸形/重叠/超预算输入不得部分发布，源table释放或改变后运行期查找仍只消费owned事实。风险：早期分配时序、ECAM地址计算与映射安全；具体预算尚未定。
2. `DEC-001`：调查实际guest→host completion桥，再确认producer、transport和结果提交。现有endpoint只负责guest内部通信，不使host成为guest capability消费者。门禁：可定位的完整交付链及独立verdict owner；必须先红（未来执行）：root只退出、不提交结果应失败，diagnostic字段变化不得改变业务verdict。依赖真实输出authority调查；不恢复Zero已暂停的Root自述/报告对象提案。
3. `DEC-006`／`DEC-002`：PCI资源publication与PS/2资源交付；连同`DEV-004`策略/硬件containment分界一起审，不先写Bochs固定profile。门禁：resource事实、claim与撤销各有唯一owner；必须先红（未来执行）：stale generation、范围外映射与死亡driver不能扩大或保留未经证明的effect。风险：硬件authority与owner-death quiesce；需要Zero契约确认。
4. `ONS-007-B/C`：上述底层依赖与受限交付准备好后，分别确认table输入、OpRegion、SCI/GPE及service死亡切片，不一次确认整个uACPI迁移。

### `firmware_service`最小切片：`ONS-007-A1`（已激活host实验，guest交付未激活）

这里的`firmware_service`是先占用的用户态模块名，不代表完整firmware service已经设计或实现。第一切片只验证“Kernel交付RO ACPI证据，userspace通过`orig_base`重建自己的table视图，并能把需要修改的内容复制成自己的工作object”这一核心接线。

要解决的矛盾：Kernel不能把任意physical address authority交给userspace；uACPI又需要沿RSDP/XSDT或RSDT/FADT/DSDT引用建立自己的表集合，部分表语义还可能写入表内容。取法是Kernel提供经过验证的RO snapshot view与引用元数据，`firmware_service`维护resolver和table directory；它自行创建writable memory object并复制内容，不要求Kernel提供object-dup或COW API。代价是第一版需要一个userspace bootstrap adapter，不能直接照搬uACPI原生physical-table初始化。

执行顺序（ID稳定、可重排、不可重编号）：

- `ONS-007-A1.1`：固定最小表闭包和输入模型。只覆盖RSDP、XSDT/RSDT、FADT、DSDT；记录间接引用、`orig_base`、长度、table identity和generation。门禁：每个被读取的引用都能定位到RO view或明确失败；必须先红：未登记地址、长度溢出、越界和错误generation不得fallback到raw physical map。依赖：`ONS-007-A-MCFG`的所有权结论可引用，但不等待完整MCFG实现。风险：RSDP/root/FADT中的地址不是普通用户态指针。
- `ONS-007-A1.2`：建立userspace `table_directory`与ACPI table-reference resolver。resolver只处理table reference，不解释GAS、SystemMemory、SystemIO、PCIConfig或FACS authority。门禁：同signature多实例、重叠区间、重复orig_base和动态userspace table有明确身份；必须先红：把GAS或未登记physical address当table view时拒绝。依赖：A1.1；不新增Kernel ABI前先使用实验输入/host模型验证算法边界。
- `ONS-007-A1.3`：实现userspace-owned table copy。service从RO view按完整table length创建自己的writable object并复制内容，复制后只在private copy上运行可变语义；RO snapshot、Kernel typed facts和其他table record不受改变。门禁：DataTableRegion类写入只能落在private copy；必须先红：源view写入、复制越界、截断table和copy后identity/length错误均失败。依赖：A1.1/A1.2；不做Kernel object clone/COW。
- `ONS-007-A1.4`：验证最小uACPI bootstrap adapter。先让userspace从固定RSDP→XSDT/RSDT→FADT→DSDT闭包建立virtual table集合，再尝试namespace load；禁止OSL对未登记physical address raw map。门禁：合法闭包可到达明确namespace结果；缺表、坏长度、坏checksum、未授权地址和受限写入得到typed失败，不静默回退Kernel interpreter。必须先红：删除/篡改RO源、翻转一个引用或把写入目标退回RO view时，具体断言失败。依赖：A1.1-A1.3；风险：uACPI原生初始化可能仍假定RSDP物理链，需要adapter而不是逐表`install`后就宣称完成。
- `ONS-007-A1.5`：只读切片复审与边界收口。确认哪些内容属于snapshot、userspace table state、typed fact和future broker；不在本切片定义FACS live access、OpRegion syscall、SCI/GPE ACK、service restart或最终snapshot ABI。门禁：实现前后四类owner可由源码和测试逐项定位；fresh review针对table address authority、copy生命周期和uACPI初始化入口。

第一切片完成定义：不能只“启动了一个名为`firmware_service`的进程”。必须有真实的userspace table directory、`orig_base` resolver、private copy和最小uACPI bootstrap执行路径；至少有一个正常闭包和多个具体typed负例。QEMU/真实firmware不自动证明resolver的所有权语义；host模型与guest执行分别报告。

当前进度：A1.1/A1.2已有Python host模型及具体正常/负例；ones guest 已有 `firmware-probe`：通过 FWMW/window 用真实 QEMU uACPI namespace 找到 PNP0501/UID2 并校验 COM2 `_CRS`（不发布、无硬件 effect）；A1.3/A1.4 尚未使用 Zero memory object/guest private copy；A1.5已有目录复审并修正builder预算与typed错误，bootstrap三项oracle finding已修复并经定向fresh复核关闭。模型在`services/firmware_service/src/table_directory.py`，真实库实验为`tools/verify_firmware_bootstrap.py`；实际命令、证据与剩余依赖归`doc/progress.md`。host实验及其bootstrap复审已收口，但动态表身份、Zero object和guest交付未完成，不将host执行标为完整A1或生产firmware_service。

不做清单：FACS不复制成假共享状态；不提供Kernel `memory_object_dup()`；不把原始physical address映射成userspace authority；不为了兼容uACPI而修改RO snapshot里的地址或checksum；不实现完整AML policy、OpRegion、GPE、Notify、SCI重arm或自动重启。

下一步依赖核查：公开`zero/experimental/memory_object.h`已有CREATE/MAP/UNMAP/PROTECT/SEAL，Kernel分派在`src/kernel/syscall/syscall.c`，ones process probe已消费CREATE；不需要新dup接口。真实firmware输入已由Zero construction epoch 3 的`FWMW` attachment交付window handle/region count/RSDP physical；ones root 已在QEMU中校验RSDP（T-FW-4a），并完成uACPI initialize/namespace_load（T-FW-4b，`\_SB` 可定位）。construction epoch 4 已删除`FWTB` key/payload；ones root只消费`FWMW`。

建议下一确认点是A1真实输入的窄候选：Kernel-owned复制与验证完成后，交付RO snapshot及orig_base目录，userspace继续自行创建writable object并复制内容。只设计最小闭包的交付owner、发布时间、预算、失败与存活条件；不借此批准最终ABI、FACS或broker。把host fixture装进bundle可独立验证guest copy，但只能证明合成输入，不关闭真实snapshot交付缺口。此处记录依赖，不新增Kernel实现授权；`ONS-007-A-MCFG`及现有暂停项保持原状态。

维护者已授权开始上述交付设计；候选及待裁矛盾归`doc/firmware-service-audit.md`的“`ONS-007-A1`真实输入交付设计（PROPOSED）”。当前先暂停该跨仓设计，等待Zero侧`DSN-001`（执行许可与永久不可变性）及snapshot/memory rights契约收拢；不继续在ones单方面细化handoff字段、view权限或预算。已有host证据与候选调查保留，不激活Kernel实现、动态表或硬件broker。

未激活欠账索引（不是并行执行队列）：

- `DEV-001`：完整uACPI/AML仍在Kernel；MCFG只是第一处运行期依赖，不关闭整体迁移。
- `DEV-004`：Catalog/profile/manifest/matching等策略仍需迁移；不可绕过authority/effect/revoke及死亡后containment留Kernel。
- `DEV-007`：production root已外置，integration仍有embedded guest与旧交付链；相关`RT-003`保持暂停。门禁与旧断言替代映射归Zero，不在ones复制第二份迁移规范。
- Zero现有userspace init/runtime/service只按真实消费者接替，不整树迁移。旧AHCI/Bochs/Gen9实现已删除，不列成“搬现有driver”的任务；新driver按`ONS-003`实施。

### ONS-001：独立构建、独立启动

状态：完成窄切片；不可扩写成完整init迁移。

矛盾：ones必须独立维护，Zero又是公开ABI与当前启动机制的事实源。直接引用Zero源码最省事，却会让“两仓”只是目录分裂；立即复制全部ABI又会产生漂移。

当前取法：按消费者导出最小公开头快照，构建时校验snapshot identity；bundle packer和联合runner作为明确外部输入，不复制QEMU生命周期。

门禁：

- ones init只链接自己的源和显式ABI snapshot。
- 真实QEMU启动并退出，dump中明确为`root-main-thread-exit`且`main_source=thread-exit`。
- 删除公开头不能回退到Zero私有头；修改snapshot内容必须在构建前拒绝。

证据：`out/build/manifest.json`、`out/smoke/dump.json`、`out/smoke/manifest.json`。

### ONS-002：最小用户态运行时与父子进程

矛盾：直接搬Zero现有runtime最快，但会把当前服务内部约束变成ones的长期接口；完全重写则无法尽快验证真实消费者。

候选思想：先按一个真实应用的最小调用集建立runtime，接口从消费者反推；不做“大而全SDK”。代价是早期API会随消费者迁移，但实验ABI本来允许成对迁移。

步骤与门禁：

- `ONS-002-A`：追踪公开launch、WAIT、IPC、memory与bundle多member路径，记录定义、真实调用者、权限和释放路径。门禁是形成可定位的接线说明，不能仅列header名称。必须先红：缺失必要公开输入时明确拒绝，不回退私有头或隐式Zero源码。
- `ONS-002-B`：ones init保持存活，启动独立子程序并通过公开WAIT观察终态。门禁是QEMU正常及异常子进程结果均可复跑；必须先红：改坏子进程结果命中具体用户态断言。
- `ONS-002-C`：独立服务与client完成有界请求/回复，收拢实际需要的runtime封装。门禁是QEMU真实跨进程通信与连接关闭验证；必须先红：错回复、对端退出或无权请求分别命中预期结果，不靠串口文本猜业务成功。

风险：跨进程authority传递、子进程遗留资源、服务退出后等待者不醒。复用已有公开契约，不自行发明子树终止或通用服务重启协议。

必须先红：删掉或改变子进程预期结果时，联合测试必须命中具体用户态断言；panic、timeout和runner-error不算负证。

依赖：ONS-001。保留Zero现有private integration消费者，不把它们宣称已迁移。

### ONS-003：第一个用户态服务与输出/输入设备

矛盾：没有服务和driver，ones只是能退出的init；先做通用driver框架又是在没有消费者时扩大机制。

当前方向：选择一个能让人看到真实进展的设备路径，driver作为ones组件通过明确Kernel ABI获得authority；服务拥有策略，Kernel只保留不可绕过的机制。

门禁：

- authority来源、设备effect owner、失败和撤销边界写清。
- 无权请求具体拒绝。
- 正常服务不依赖Kernel私有测试入口。

依赖：ONS-002的服务路径；host-only解析测试可提前执行。选定首个显示backend为QEMU PCI Bochs VGA，随后PS/2键盘。不预建通用driver registry。

步骤与门禁：

- `ONS-003-A`：核实PCI设备`1234:1111`的发现、BAR资源、typed claim、MMIO映射及回收；另查PS/2控制器端口/IRQ如何进入公开资源路径。门禁是每项authority及effect都有现有owner或明确缺口；必须先红：无权claim和范围外映射具体拒绝。发现Kernel缺口进入候选清单，禁止硬编码物理地址或临时后门。
- `ONS-003-B`：用户态Bochs backend通过当前设备BAR设置固定模式，校验readback、pitch、像素格式及范围，显示色块/渐变/动态计数。门禁是真实QEMU显示观测与边界测试；必须先红：错误范围或不支持模式被显式拒绝。无DMA、GPU加速或通用VGA兼容承诺。
- `ONS-003-C`：单client display service接收独立应用的帧，不把设备authority交给应用。实施前提出最小buffer契约：owner、提交点、写入权、复用点、限额、退出与失败结果。门禁是动态帧及client退出路径实际验证；必须先红：非法尺寸、重复/失效提交及越预算请求不能损坏服务或越界写。协议未经确认时只做候选和不依赖候选的backend工作。
- `ONS-003-D`：已完成键盘侧的窄切片——一个PS/2控制器owner管理命令/数据通道，键盘事件经endpoint到达独立client，含撤销/重claim生命周期；边界与证据见`doc/ps2-input-tree.md`（`G-INPUT-1`）。鼠标仍归`ONS-005`，dispatcher仍归`ONS-003-E`。门禁是host序列测试与QEMU按下/释放、命令回复混入、扩展序列、timeout测试；必须先红：截断/非法序列不得产生伪造按键，硬件等待不能无限循环。PS/2资源尚不可授权时，host解析完成只能标为部分完成。
- `ONS-003-E`：input dispatcher汇聚有界设备事件流，display service拥有焦点与应用路由，不能各维护一份焦点authority。实施前确认事件、断线、overflow及状态恢复语义。门禁是测试应用显示按下/释放且慢消费者不拖死无关路径；必须先红：丢失释放/队列溢出不能永久卡键。第一版只有一个授权client，不做桌面快捷键或键盘布局系统。

风险：MMIO缓存属性、设备撤销后的访问、帧buffer读写竞争、控制器回复误判为输入、溢出后状态漂移。显示效果与隔离证据分开；截图不证明authority与回收。硬件生命周期/共享buffer改动按适用规则做fresh-context复审。

### ONS-004：Doom最小运行

矛盾：Doom能给用户态真实牵引，但完整移植会同时暴露C runtime、资源读取、时钟、显示和输入多个缺口。

顺序：先让游戏逻辑使用受限WAD输入运行并生成帧，再接显示与键盘；声音、存档、磁盘VFS和网络不作为第一门禁。

门禁：以实际选定Doom源码和WAD许可为准，分别证明构建、资源读取、计时、画面和输入；“编译成功”不算能玩。

依赖：ONS-002；无显示的帧生成可在ONS-003接硬件期间推进；可玩验收依赖ONS-003-C/E。

步骤与门禁：

- `ONS-004-A`：固定实际Doom源码来源/identity，审查许可，实查stdio、分配、时间及平台钩子依赖；确定合法WAD来源。门禁是依赖与许可清单可核对；必须先红：资源缺失/错误identity不能静默换用其他数据。未获批准不下载/导入依赖，不把商业WAD纳入仓库。
- `ONS-004-B`：最小C runtime与只读内存资源后端，先构建并有界生成帧。门禁是实际游戏路径执行、资源读取与帧输出验证；必须先红：截断/非法资源、分配失败和范围外读取得到明确失败，不伪造帧作结果。不得为stdio提前建完整VFS。
- `ONS-004-C`：接display/input、单调时钟与有界等待。门禁是QEMU真实画面及启动游戏、移动、转向、退出的输入证人，记录backend/topology/产物identity；必须先红：失效服务连接和错误帧提交被处理，不无限等待。记录帧进度与资源预算，不以长压测替代生命周期证明。

风险：第三方假设、计时单位、堆耗尽、资源许可。host帧生成不冒充guest可玩，合成输入不冒充真机键盘。

### ONS-005：PS/2鼠标与指针

依赖：ONS-003-D/E；不阻塞ONS-004第一版可玩。

矛盾：鼠标是第二个真实输入源，能检验dispatcher是否只为键盘写死；但另建控制器driver会产生共享硬件owner冲突。

取法：复用唯一PS/2控制器owner，增加有界鼠标packet解析，先基本移动/按钮，不预做所有扩展设备。需求树：`doc/ps2-pointer-tree.md`（`G-INPUT-2`；键鼠共主与两路等待的候选矩阵在其“候选与决策”）。

门禁：host验证packet同步与错误恢复，QEMU验证移动、按钮和断线/溢出语义；必须先红：错位/截断packet不能产生失控位移或永久按下。风险是键鼠回复串流混淆；不能只有正常三字节packet证人。

### ONS-006：最小多surface compositor

依赖：ONS-003-C/E与ONS-005；先有第二个真实surface消费者再实现合成。

矛盾：单client显示不需要窗口系统，但光标或第二应用出现后，显示层必须统一拥有层次、可见性与输入命中，不能让dispatcher另猜窗口位置。

取法：从应用surface加光标开始，CPU合成；再以第二个测试应用验证焦点与遮挡。不拆出额外display manager服务，不引入GPU框架。

门禁：实施前确认surface/buffer生命周期、限额、焦点与坐标转换；实际验证合成、销毁、失效client和路由一致。必须先红：失效surface引用、越界坐标及被遮挡/无焦点client抢输入被明确拒绝或按确认语义处理。风险是场景与焦点双authority、buffer竞争和慢client影响整体；适用独立复审后才能宣称完成。

### ONS-007：独立firmware_service与uACPI迁移

高层职责依据：Zero `doc/roadmap/device-graph.md`的CONFIRMED裁决。不是新提议；当前Kernel-resident实现是待迁移状态，不能以Doom赶进度保留为长期边界。

矛盾：PS/2等设备需要firmware发现及资源事实，但完整AML解释器在Kernel会扩大可信闭包；简单搬库又需要table、OpRegion及SCI/GPE authority，不能给用户态任意physical/PIO/PCI config权限解决。

依赖：userspace service实施依赖ONS-002服务基础；Kernel boot-critical事实的调查可独立进行。具体跨仓接口必须按Zero治理确认后实施。先切断Kernel运行期对解释器table内存的借用，再讨论只读table输入与namespace初始化，随后逐个接受限OpRegion、事件、资源publication；不是一次全搬后才测试。

- `ONS-007-A`：盘点Kernel消费者、公开输入缺口、table ownership、OpRegion范围与SCI/GPE路径；形成PROPOSED最小切片。门禁是每个保留Kernel事实与迁出策略有唯一owner、源码位置、失败语义及验证入口；必须先红：未授权资源访问候选明确拒绝，而不是允许后再补沙箱。
- `ONS-007-B`：接口获确认后，独立构建firmware_service，实际用户态初始化namespace。门禁是合法table输入执行与错误table明确拒绝；必须先红：畸形/失效输入不能越界或静默回退到Kernel interpreter。库导入、许可与构建闭包需单独批准。
- `ONS-007-C`：逐步接资源发现、scoped broker与SCI/GPE事件，迁移真实消费者并退旧路径。门禁是硬件事件及service退出后fail-closed验证、Kernel production closure不再包含完整解释器；必须先红：未授权OpRegion、失效generation或错误ACK不得扩大访问或重新unmask。适用独立review，QEMU不冒称真机证明。

风险：boot-critical ACPI事实仍须Kernel独立验证，GPE/Notify异步生命周期不能靠源码搬家解决。用户暂未确认的接口只作候选，不借高层迁移裁决自动批准细节。

## Goal执行规则

- 本计划是远期路线，不表示全部公共契约已经确认。goal可连续推进所有依赖满足且授权明确的切片；阶段完成即进入下一项，不因“本轮只做一项”停工。
- 主代理直接推进，默认编译`-j2`、QEMU串行；只为独立高风险review使用fresh context，不重复委派整条开发链。
- 每个子ID记录状态、修改、实际命令、产物identity、直接观测、失败和未覆盖范围。只有门禁及先红证人满足才标完成；host/guest/真机分别报告。
- 新Kernel ABI、authority、共享buffer/IPC契约、并发或硬件生命周期变更，先形成PROPOSED候选及反例、替代方案、失败语义、验证方法，再按两仓治理取得确认。睡眠期间没有回复不等于授权。
- 遇到确认点，继续独立工作：PS/2 host解析、Doom依赖调查、已确认路径的测试与文档。被阻塞项写明具体代码位置和所需决定；没有可独立推进的工作才停止。不绕过gate、不造假backend、不重复盲跑。
- 不自动commit/push、不创建远端、不改许可、不自动下载第三方依赖；新依赖需要确认。本轮编辑计划不启动goal或开发任务。
- goal结束交付：完成ID、未完成ID及原因、复跑入口、工作树差异、证据位置和需要维护者决定的最小清单。不把剩余问题埋在日志里。

## 当前不做清单

- 完整桌面、窗口装饰、通用plugin/driver registry：缺乏当前消费者，不是第一版Doom需要。
- GPU加速、DMA、通用显卡支持：Bochs CPU framebuffer路径先证明可用，不扩大Kernel硬件契约。
- 声音、网络、完整磁盘VFS、存档：不属于第一版可玩门禁；后续以实际需求另立稳定ID。
- 全量迁移Zero的`user/`或固化SDK：职责与实验接口仍在收紧，按消费者迁移。
- 服务自动重启与全子树故障恢复：先验证现有退出边界，不假称已有完整恢复机制。

## 两仓规则

- Zero拥有Kernel、公开ABI契约、硬件机制和Kernel侧验证。
- ones拥有init、runtime/SDK封装、服务、driver、应用接线和用户态验证。
- 一个事实只有一个owner；ones snapshot是构建输入记录，不是第二份ABI权威。
- 联合测试复用Zero Scaffold；ones只负责准备输入、调用runner、保存联合manifest，不复制QEMU生命周期。
- 跨仓接口变化必须同时提供Zero契约身份和ones消费者验证；实验接口破坏时同步迁移，不建立无批准的兼容层。
- 后续goal不授权commit、push或远端创建；Zero此前存档的授权不延伸到ones或下一轮改动。
